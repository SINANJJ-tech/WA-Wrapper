/*
 * whatsapp-web-wrapper.c  (v2)
 * ----------------------------
 * A minimal native Linux desktop wrapper for WhatsApp Web.
 * GTK3 + WebKit2GTK, single file.
 *
 * Features:
 *   - Real browser engine rendering https://web.whatsapp.com
 *   - Persistent profile: QR login survives restarts
 *       ~/.local/share/whatsapp-web-wrapper
 *   - Header bar: Back / Forward / Reload + live page title
 *   - target="_blank" links open in the default system browser; foreign
 *     redirects are blocked (wrapper stays on the rails)
 *   - Notification permission auto-granted => desktop notifications
 *   - Voice notes / calls: MediaSource, autoplay, JS enabled; camera and
 *     microphone (getUserMedia/WebRTC) permission requests are explicitly
 *     recognised and granted so in-app voice & video calls work
 *   - Saved media folder is configurable three ways: the folder button in
 *     the header bar (persisted to ~/.config/whatsapp-web-wrapper/config),
 *     --media-dir=DIR, or WW_MEDIA_DIR env var (higher priority wins).
 *     Every web download is redirected there, with automatic "(1)", "(2)"
 *     de-duplication. Default stays ~/Downloads.
 *   - System tray icon (drawn at runtime with Cairo, no image files needed);
 *     closing the window hides it to the tray instead of quitting
 *   - MPRIS2 D-Bus media player interface => keyboard media keys
 *     (play/pause etc.) control audio/video elements inside the page
 *   - Single instance enforced via session-bus name ownership
 *     (override with env var WW_MULTI=1)
 *
 * Build:
 *   sudo apt install build-essential libgtk-3-dev libwebkit2gtk-4.1-dev
 *   make            # or see Makefile for the raw gcc line
 *
 * Run:
 *   ./whatsapp-web-wrapper
 */

/* GtkStatusIcon is deprecated-but-still-the-portable choice for a plain
 * GTK3 tray without extra dependencies (AppIndicator). Silence warnings. */
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"

#include <gtk/gtk.h>
#include <webkit2/webkit2.h>
#include <jsc/jsc.h>
#include <sys/stat.h>
#include <unistd.h>
#include <errno.h>
#include <string.h>

#define WHATSAPP_URL   "https://web.whatsapp.com"
#define PROFILE_DIR    ".local/share/whatsapp-web-wrapper"
#define MPRIS_BUS_NAME "org.mpris.MediaPlayer2.WhatsAppWebWrapper"
#define MPRIS_OBJ_PATH "/org/mpris/MediaPlayer2"
#define POLL_SECONDS   2

static GtkWidget      *window        = NULL;
static WebKitWebView  *web_view      = NULL;
static GtkLabel       *title_label   = NULL;
static GtkStatusIcon  *tray_icon     = NULL;
static gboolean        tray_ok       = FALSE;
static GDBusConnection *session_conn = NULL;
static gboolean        mpris_playing = FALSE;
static gchar          *media_dir     = NULL;   /* configurable download folder */

/* ================================================================= */
/* Small helpers                                                      */
/* ================================================================= */

/* Known upstream noise (WebKitGTK / GtkStatusIcon internals) that we
 * cannot fix from here and which does not indicate a problem in this
 * wrapper. Suppress ONLY these two exact patterns; everything else is
 * logged normally. */
static void noise_filter(const gchar *domain, GLogLevelFlags level,
                         const gchar *message, gpointer data)
{
    (void)level; (void)data;
    if (strstr(message, "g_atomic_ref_count_dec") ||
        strstr(message, "gtk_widget_get_scale_factor"))
        return;                                   /* drop known noise */
    g_log_default_handler(domain, level, message, NULL);
}

static void install_noise_filter(void)
{
    g_log_set_handler("GLib",   G_LOG_LEVEL_CRITICAL, noise_filter, NULL);
    g_log_set_handler("GObject", G_LOG_LEVEL_CRITICAL, noise_filter, NULL);
    g_log_set_handler("Gtk",    G_LOG_LEVEL_CRITICAL | G_LOG_LEVEL_WARNING,
                      noise_filter, NULL);
}

static void ensure_profile_dir(gchar **out_dir)
{
    const char *home = g_get_home_dir();
    g_return_if_fail(home != NULL);
    gchar *dir = g_build_filename(home, PROFILE_DIR, NULL);
    g_mkdir_with_parents(dir, 0700);
    /* NOTE: do not trust the return value - GLib changed its return
     * semantics in newer versions; verify with stat instead. */
    struct stat st;
    if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
        g_warning("Could not create profile dir %s: %s - using default",
                  dir, strerror(errno));
        g_free(dir);
        dir = NULL;                     /* let WebKit fall back to XDG */
    }
    if (out_dir) *out_dir = dir; else g_free(dir);
}

static gboolean is_internal_uri(const gchar *uri)
{
    static const char *internal[] = {
        "https://web.whatsapp.com", "https://www.whatsapp.com",
        "https://wa.me", "https://api.whatsapp.com",
        "https://static.whatsapp.net", "https://cdn.whatsapp.net",
        "about:blank", NULL
    };
    for (int i = 0; internal[i]; i++)
        if (g_str_has_prefix(uri, internal[i])) return TRUE;
    return FALSE;
}

/* ================================================================= */
/* WebView callbacks                                                  */
/* ================================================================= */

static void on_title_changed(GtkWidget *w, GParamSpec *ps, gpointer d)
{
    (void)w; (void)ps; (void)d;
    const gchar *t = webkit_web_view_get_title(WEBKIT_WEB_VIEW(web_view));
    gtk_label_set_text(title_label, (t && *t) ? t : "WhatsApp Web");
}

static void on_destroy(GtkWidget *w, gpointer d) { (void)w; (void)d; gtk_main_quit(); }

/* Hide to tray on close instead of quitting (when a tray exists). */
static gboolean on_delete_event(GtkWidget *w, GdkEvent *e, gpointer d)
{
    (void)w; (void)e; (void)d;
    if (tray_ok) {
        gtk_widget_hide(window);
        return TRUE;               /* handled: window stays alive in tray */
    }
    return FALSE;                  /* default: destroy -> quit */
}

static gboolean on_load_failed(WebKitWebView *v, WebKitLoadEvent ev,
                               const gchar *uri, GError *error, gpointer d)
{
    (void)d;
    g_warning("Load failed (%d: %s): %s", ev, error ? error->message : "?", uri ? uri : "?");
    webkit_web_view_reload(v);
    return TRUE;
}

static gboolean on_decide_policy(WebKitWebView *v, WebKitPolicyDecision *decision,
                                 WebKitPolicyDecisionType type, gpointer d)
{
    (void)v; (void)d;
    if (type != WEBKIT_POLICY_DECISION_TYPE_NAVIGATION_ACTION) return FALSE;

    WebKitNavigationPolicyDecision *nav = WEBKIT_NAVIGATION_POLICY_DECISION(decision);
    WebKitNavigationAction *action = webkit_navigation_policy_decision_get_navigation_action(nav);
    const gchar *uri = webkit_uri_request_get_uri(webkit_navigation_action_get_request(action));
    if (!uri) return FALSE;

    if (is_internal_uri(uri)) {
        webkit_policy_decision_use(decision);
        return TRUE;
    }
    if (g_str_has_prefix(uri, "http://") || g_str_has_prefix(uri, "https://")) {
        if (webkit_navigation_action_is_user_gesture(action)) {
            GError *err = NULL;
            gtk_show_uri_on_window(GTK_WINDOW(window), uri, GDK_CURRENT_TIME, &err);
            if (err) { g_warning("External open failed: %s", err->message); g_error_free(err); }
        } else {
            g_warning("Blocked external navigation to: %s", uri);
        }
        webkit_policy_decision_ignore(decision);
        return TRUE;
    }
    return FALSE;                  /* mailto:, tel:, etc. -> default */
}

static void on_permission_request(WebKitWebView *v, WebKitPermissionRequest *req, gpointer d)
{
    (void)v; (void)d;

    if (WEBKIT_IS_USER_MEDIA_PERMISSION_REQUEST(req)) {
        /* Camera / microphone / screen-share request from getUserMedia.
         * This is what powers WhatsApp Web voice & video calls and voice
         * notes. Without granting it here, calls silently fail because
         * user-media requests are denied by default when unhandled. */
        gboolean audio = webkit_user_media_permission_is_for_audio_device(
            WEBKIT_USER_MEDIA_PERMISSION_REQUEST(req));
        gboolean video = webkit_user_media_permission_is_for_video_device(
            WEBKIT_USER_MEDIA_PERMISSION_REQUEST(req));
        gboolean disp  = webkit_user_media_permission_is_for_display_device(
            WEBKIT_USER_MEDIA_PERMISSION_REQUEST(req));
        g_print("[wrapper] %s media request -> granted\n",
                video ? "camera" : (audio ? "microphone" : (disp ? "screen" : "device")));
    }

    webkit_permission_request_allow(req);   /* notifications, camera, mic ... */
}

/* ================================================================= */
/* Downloads -> configurable media folder                             */
/* ================================================================= */

/* Build a non-colliding filename inside g_media_dir for the download. */
static gchar *media_destination_for(WebKitDownload *dl)
{
    const char *fname = NULL;

    WebKitURIRequest *req = webkit_download_get_request(dl);
    const char *uri = req ? webkit_uri_request_get_uri(req) : NULL;
    if (uri && *uri) {
        const char *slash = strrchr(uri, '/');
        fname = slash ? slash + 1 : uri;
        /* strip query / fragment */
        const char *q = strpbrk(fname, "?#");
        if (q) {
            static gchar buf[1024];
            g_strlcpy(buf, fname, sizeof buf);
            buf[q - fname] = '\0';
            fname = buf;
        }
    }
    if (!fname || !*fname) fname = "download";

    /* percent-decode the file name component */
    gchar *decoded = g_uri_unescape_string(fname, NULL);
    if (decoded && *decoded) fname = decoded;
    else { g_clear_pointer(&decoded, g_free); }

    /* separate stem and extension for "name (1).ext" de-duplication */
    const char *dot  = strrchr(fname, '.');
    gchar *stem = (dot && dot != fname)
                ? g_strndup(fname, dot - fname) : g_strdup(fname);
    const char *ext  = (dot && dot != fname) ? dot : "";

    gchar *dest = NULL;
    for (int n = 0; n < 1000; n++) {
        gchar *tail = (n == 0) ? g_strdup("")
                               : g_strdup_printf(" (%d)", n);
        dest = g_build_filename(media_dir, stem, tail, ext, NULL);
        if (access(dest, F_OK) != 0) { g_free(tail); break; }
        g_free(tail); g_free(dest); dest = NULL;
    }

    g_free(stem);
    g_clear_pointer(&decoded, g_free);   /* no-op if we still use it below */
    return dest ? dest : g_build_filename(media_dir, "download", NULL);
}

static void on_download_started(WebKitWebContext *ctx, WebKitDownload *dl, gpointer d)
{
    (void)ctx; (void)d;
    if (!media_dir) return;                 /* no override: keep default */

    gchar *dest = media_destination_for(dl);
    webkit_download_set_destination(dl, dest);
    webkit_download_set_allow_overwrite(dl, FALSE);   /* we de-dup ourselves */
    g_print("[wrapper] saving to %s\n", dest);
    g_free(dest);
}

/* ================================================================= */
/* CLI / env handling for the media folder                            */
/* ================================================================= */

/* Expand a leading "~" to $HOME so users can pass --media-dir=~/Photos. */
static gchar *expand_tilde(const char *path)
{
    if (path && path[0] == '~')
        return g_build_filename(g_get_home_dir(), path + 1, NULL);
    return g_strdup(path ? path : "");
}

static void apply_media_dir(const char *path)
{
    gchar *raw = expand_tilde(path);
    if (!*raw) { g_free(raw); return; }

    if (g_mkdir_with_parents(raw, 0700) == 0) {
        g_free(media_dir);
        media_dir = raw;
        /* Make the XDG default agree with our choice too, so anything else
         * that asks GLib for the download dir lands in the same folder. */
        g_setenv("XDG_DOWNLOAD_DIR", media_dir, TRUE);
        g_print("[wrapper] media downloads -> %s\n", media_dir);
    } else {
        g_warning("Cannot use media dir %s: %s (keeping current setting)",
                  raw, strerror(errno));
        g_free(raw);
    }
}

/* ================================================================= */
/* Persisted media-folder setting (GKeyFile config)                   */
/* ================================================================= */

static gchar *config_file_path(void)
{
    gchar *dir = g_build_filename(g_get_user_config_dir(),
                                  "whatsapp-web-wrapper", NULL);
    g_mkdir_with_parents(dir, 0700);
    gchar *path = g_build_filename(dir, "config", NULL);
    g_free(dir);
    return path;
}

static gchar *load_saved_media_dir(void)
{
    GKeyFile *kf = g_key_file_new();
    gchar *path = config_file_path();
    gchar *result = NULL;
    if (g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, NULL) &&
        g_key_file_has_key(kf, "core", "media_dir", NULL)) {
        result = g_key_file_get_string(kf, "core", "media_dir", NULL);
    }
    g_free(path);
    g_key_file_free(kf);
    return result;
}

static void save_media_dir(const char *dir)
{
    GKeyFile *kf = g_key_file_new();
    g_key_file_set_string(kf, "core", "media_dir", dir);
    gchar *data = g_key_file_to_data(kf, NULL, NULL);
    gchar *path = config_file_path();
    if (!g_file_set_contents(path, data, -1, NULL))
        g_warning("Could not save media-folder setting to %s", path);
    g_free(path); g_free(data); g_key_file_free(kf);
}

/* Header-bar folder button: pick where downloaded media is stored. */
static void on_btn_media_dir(GtkWidget *w, gpointer d)
{
    (void)d;
    GtkWidget *dlg = gtk_file_chooser_dialog_new(
        "Where should saved media go?", GTK_WINDOW(window),
        GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER,
        "_Cancel", GTK_RESPONSE_CANCEL,
        "_Save here", GTK_RESPONSE_ACCEPT, NULL);

    const char *start = media_dir ? media_dir : g_get_home_dir();
    gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(dlg), start);
    gtk_file_chooser_set_do_overwrite_confirmation(
        GTK_FILE_CHOOSER(dlg), TRUE);

    /* Show what the current target is, above the picker. */
    GtkWidget *area = gtk_dialog_get_content_area(GTK_DIALOG(dlg));
    gchar *cur = media_dir
        ? g_strdup_printf("Downloads are saved to:  %s", media_dir)
        : g_strdup_printf("Downloads currently go to your system default (%s/Downloads)",
                          g_get_home_dir());
    GtkWidget *lbl = gtk_label_new(cur);
    gtk_widget_set_halign(lbl, GTK_ALIGN_START);
    gtk_widget_set_margin_start(lbl, 12);
    gtk_widget_set_margin_top(lbl, 8);
    gtk_box_pack_start(GTK_BOX(area), lbl, FALSE, FALSE, 0);
    g_free(cur);

    if (gtk_dialog_run(GTK_DIALOG(dlg)) == GTK_RESPONSE_ACCEPT) {
        gchar *folder = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dlg));
        if (folder && *folder) {
            apply_media_dir(folder);              /* creates dir if needed */
            if (media_dir) {
                save_media_dir(media_dir);        /* persist across restarts */
                gtk_widget_set_tooltip_text(w, media_dir);
            }
        }
        g_free(folder);
    }
    gtk_widget_destroy(dlg);
}

/* ================================================================= */
/* Header bar buttons                                                 */
/* ================================================================= */

static void on_btn_back(GtkWidget *w, gpointer d)   { (void)w;(void)d; webkit_web_view_go_back(web_view); }
static void on_btn_fwd(GtkWidget *w, gpointer d)    { (void)w;(void)d; webkit_web_view_go_forward(web_view); }
static void on_btn_reload(GtkWidget *w, gpointer d) { (void)w;(void)d; webkit_web_view_reload(web_view); }

/* ================================================================= */
/* System tray (GtkStatusIcon) + menu                                 */
/* ================================================================= */

/* Draw a WhatsApp-ish green disc with a white speech bubble at runtime. */
static GdkPixbuf *make_tray_pixbuf(int size)
{
    cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, size, size);
    cairo_t *cr = cairo_create(surf);
    double c = size / 2.0;

    cairo_arc(cr, c, c, c - 1, 0, 2 * G_PI);                     /* green disc   */
    cairo_set_source_rgb(cr, 0x25/255.0, 0xD3/255.0, 0x66/255.0);
    cairo_fill(cr);

    cairo_set_source_rgb(cr, 1, 1, 1);                           /* bubble       */
    cairo_set_line_width(cr, size * 0.09);
    cairo_arc(cr, c, c * 0.95, c * 0.50, 0, 2 * G_PI);
    cairo_stroke(cr);

    cairo_move_to(cr, c * 0.60, c * 1.30);                       /* tail         */
    cairo_line_to(cr, c * 0.52, c * 1.78);
    cairo_line_to(cr, c * 1.00, c * 1.48);
    cairo_close_path(cr);
    cairo_fill(cr);

    cairo_destroy(cr);
    GdkPixbuf *pb = gdk_pixbuf_get_from_surface(surf, 0, 0, size, size);
    cairo_surface_destroy(surf);
    return pb;
}

static void tray_show_hide(GtkStatusIcon *icon, gpointer d)
{
    (void)icon; (void)d;
    if (gtk_widget_get_visible(window)) gtk_widget_hide(window);
    else { gtk_widget_show_all(window); gtk_window_present(GTK_WINDOW(window)); }
}

static void on_tray_activate(GtkStatusIcon *icon, guint button,
                             guint time, gpointer d)
{
    (void)icon; (void)button; (void)time; (void)d;
    tray_show_hide(NULL, NULL);
}

static void on_menu_quit(GtkMenuItem *item, gpointer d) { (void)item; (void)d; gtk_main_quit(); }

static void on_tray_popup(GtkStatusIcon *icon, guint button,
                          guint time, gpointer d)
{
    (void)button; (void)time; (void)d;
    GtkWidget *menu = gtk_menu_new();
    GtkWidget *show = gtk_menu_item_new_with_label("Show / Hide WhatsApp");
    GtkWidget *quit = gtk_menu_item_new_with_label("Quit");
    g_signal_connect(show, "activate", G_CALLBACK(tray_show_hide), NULL);
    g_signal_connect(quit, "activate", G_CALLBACK(on_menu_quit), NULL);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), show);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), quit);
    gtk_widget_show_all(menu);
    gtk_menu_popup_at_pointer(GTK_MENU(menu), NULL);   /* GTK 3.22+ */
    (void)icon;
}

static void setup_tray(void)
{
    GdkPixbuf *pb = make_tray_pixbuf(32);
    if (!pb) return;
    tray_icon = gtk_status_icon_new_from_pixbuf(pb);
    g_object_unref(pb);
    if (!tray_icon) return;

    gtk_status_icon_set_title(tray_icon, "WhatsApp Web");
    g_signal_connect(tray_icon, "activate",   G_CALLBACK(on_tray_activate), NULL);
    g_signal_connect(tray_icon, "popup-menu", G_CALLBACK(on_tray_popup),    NULL);
    tray_ok = TRUE;
}

/* ================================================================= */
/* MPRIS2 media-player interface (keyboard media keys)                */
/* ================================================================= */

#define JS_QUERY_PLAYING \
  "(() => { try { const m = [...document.querySelectorAll('audio,video')];" \
  "return String(m.some(x => !x.paused && x.currentTime > 0)); } catch (e) { return 'false'; } })()"

#define JS_TOGGLE_PLAY \
  "(() => { try { const m = [...document.querySelectorAll('audio,video')];" \
  "const p = m.some(x => !x.paused && x.currentTime > 0);" \
  "m.forEach(x => { if (p) x.pause(); else x.play().catch(() => {}); });" \
  "return 'ok'; } catch (e) { return 'err'; } })()"

#define JS_PLAY \
  "(() => { try { [...document.querySelectorAll('audio,video')].forEach(x => x.play().catch(() => {})); return 'ok'; } catch (e) { return 'err'; } })()"

#define JS_PAUSE \
  "(() => { try { [...document.querySelectorAll('audio,video')].forEach(x => x.pause()); return 'ok'; } catch (e) { return 'err'; } })()"

static void run_page_js(const char *script)
{
    if (web_view)
        webkit_web_view_evaluate_javascript(web_view, script, -1,
                                            NULL, NULL, NULL, NULL, NULL);
}

static void mpris_emit_status_changed(void)
{
    if (!session_conn) return;
    GVariantBuilder pb;
    g_variant_builder_init(&pb, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&pb, "{sv}", "PlaybackStatus",
                          g_variant_new_string(mpris_playing ? "Playing" : "Paused"));
    GVariantBuilder ab;
    g_variant_builder_init(&ab, G_VARIANT_TYPE("as"));
    GVariant *params = g_variant_new("(sa{sv}as)",
                                     "org.mpris.MediaPlayer2.Player", &pb, &ab);
    g_dbus_connection_emit_signal(session_conn, NULL, MPRIS_OBJ_PATH,
                                  "org.freedesktop.DBus.Properties",
                                  "PropertiesChanged", params, NULL);
}

/* poll the page for actually-playing media and keep MPRIS in sync */
static void on_eval_result(GObject *src, GAsyncResult *res, gpointer d)
{
    (void)src; (void)d;
    GError *error = NULL;
    JSCValue *v = webkit_web_view_evaluate_javascript_finish(
                      WEBKIT_WEB_VIEW(web_view), res, &error);
    if (!error && v) {
        const gchar *s = jsc_value_to_string(v);   /* owned by caller */
        gboolean playing = s && g_strcmp0(s, "true") == 0;
        g_free((gchar *) s);
        if (playing != mpris_playing) {
            mpris_playing = playing;
            mpris_emit_status_changed();
        }
    } else if (error) {
        g_clear_error(&error);
    }
    if (v) g_object_unref(v);
}

static gboolean poll_timer(gpointer d)
{
    (void)d;
    if (web_view && session_conn)
        webkit_web_view_evaluate_javascript(web_view, JS_QUERY_PLAYING, -1,
                                            NULL, NULL, NULL,
                                            (GAsyncReadyCallback) on_eval_result, NULL);
    return G_SOURCE_CONTINUE;
}

/* ---- introspection ---------------------------------------------- */

static const char *MPRIS_INTROSPECTION =
"<node>"
" <interface name='org.freedesktop.DBus.Properties'>"
"  <method name='Get'>"
"   <arg type='s' name='interface' direction='in'/>"
"   <arg type='s' name='property'  direction='in'/>"
"   <arg type='v' name='value'     direction='out'/></method>"
"  <method name='GetAll'>"
"   <arg type='s' name='interface' direction='in'/>"
"   <arg type='a{sv}' name='properties' direction='out'/></method>"
"  <method name='Set'>"
"   <arg type='s' name='interface' direction='in'/>"
"   <arg type='s' name='property'  direction='in'/>"
"   <arg type='v' name='value'     direction='in'/></method>"
" </interface>"
" <interface name='org.mpris.MediaPlayer2'>"
"  <property name='Identity'            type='s'     access='read'/>"
"  <property name='DesktopEntries'      type='aa{sv}' access='read'/>"
"  <property name='SupportedUriSchemes' type='as'    access='read'/>"
"  <property name='CanQuit'             type='b'     access='read'/>"
"  <property name='CanRaise'            type='b'     access='read'/>"
"  <method name='Raise'/>"
"  <method name='Quit'/>"
" </interface>"
" <interface name='org.mpris.MediaPlayer2.Player'>"
"  <property name='PlaybackStatus' type='s'    access='read'/>"
"  <property name='Loop'           type='as'   access='read'/>"
"  <property name='Metadata'       type='a{sv}' access='read'/>"
"  <property name='Rate'           type='d'    access='read'/>"
"  <property name='Shuffle'        type='b'    access='read'/>"
"  <property name='CanControl'     type='b'    access='read'/>"
"  <property name='CanPlay'        type='b'    access='read'/>"
"  <property name='CanPause'       type='b'    access='read'/>"
"  <method name='Play'/>"
"  <method name='Pause'/>"
"  <method name='PlayPause'/>"
"  <method name='Stop'/>"
"  <method name='Next'/>"
"  <method name='Previous'/>"
" </interface>"
"</node>";

static void mpris_fill_iface_props(const char *iface, GVariantBuilder *b)
{
    if (g_strcmp0(iface, "org.mpris.MediaPlayer2") == 0) {
        g_variant_builder_add(b, "{sv}", "Identity", g_variant_new_string("WhatsApp Web Wrapper"));
        GVariantBuilder de;
        g_variant_builder_init(&de, G_VARIANT_TYPE("aa{sv}"));   /* empty */
        g_variant_builder_add(b, "{sv}", "DesktopEntries", g_variant_builder_end(&de));
        const char *schemes[] = { "http", "https", NULL };
        g_variant_builder_add(b, "{sv}", "SupportedUriSchemes",
                              g_variant_new_strv(schemes, -1));
        g_variant_builder_add(b, "{sv}", "CanQuit",  g_variant_new_boolean(TRUE));
        g_variant_builder_add(b, "{sv}", "CanRaise", g_variant_new_boolean(TRUE));
    } else if (g_strcmp0(iface, "org.mpris.MediaPlayer2.Player") == 0) {
        g_variant_builder_add(b, "{sv}", "PlaybackStatus",
                              g_variant_new_string(mpris_playing ? "Playing" : "Paused"));
        const char *loop[] = { "None", NULL };
        g_variant_builder_add(b, "{sv}", "Loop", g_variant_new_strv(loop, -1));
        GVariantBuilder md;
        g_variant_builder_init(&md, G_VARIANT_TYPE("a{sv}"));
        g_variant_builder_add(&md, "{sv}", "mpris:trackid",
                              g_variant_new_string("/org/mpris/MediaPlayer2/Track/live"));
        g_variant_builder_add(b, "{sv}", "Metadata", g_variant_builder_end(&md));
        g_variant_builder_add(b, "{sv}", "Rate",       g_variant_new_double(1.0));
        g_variant_builder_add(b, "{sv}", "Shuffle",    g_variant_new_boolean(FALSE));
        g_variant_builder_add(b, "{sv}", "CanControl", g_variant_new_boolean(TRUE));
        g_variant_builder_add(b, "{sv}", "CanPlay",    g_variant_new_boolean(TRUE));
        g_variant_builder_add(b, "{sv}", "CanPause",   g_variant_new_boolean(TRUE));
    }
}

static void mpris_method_call(GDBusConnection *conn, const char *sender,
                              const char *path, const char *iface,
                              const char *method, GVariant *params,
                              GDBusMethodInvocation *inv, gpointer d)
{
    (void)conn; (void)sender; (void)path; (void)d;

    /* ---- org.freedesktop.DBus.Properties ---- */
    if (g_strcmp0(iface, "org.freedesktop.DBus.Properties") == 0) {
        if (g_strcmp0(method, "Get") == 0) {
            const char *piface, *pname;
            g_variant_get(params, "(ss)", &piface, &pname);
            GVariantBuilder b;
            g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
            mpris_fill_iface_props(piface, &b);
            GVariant *dict = g_variant_builder_end(&b);
            GVariant *found = NULL;
            GVariantIter it;
            const char *k; GVariant *v;
            g_variant_iter_init(&it, dict);
            while (g_variant_iter_next(&it, "{&sv}", &k, &v)) {
                if (g_strcmp0(k, pname) == 0) { found = g_variant_ref(v); break; }
            }
            g_variant_unref(dict);
            if (!found) {
                g_dbus_method_invocation_return_error(inv, G_DBUS_ERROR,
                    G_DBUS_ERROR_UNKNOWN_PROPERTY, "No property %s", pname);
                return;
            }
            g_dbus_method_invocation_return_value(inv, g_variant_new("(v)", found));
            g_variant_unref(found);
            return;
        }
        if (g_strcmp0(method, "GetAll") == 0) {
            const char *piface;
            g_variant_get(params, "(s)", &piface);
            GVariantBuilder b;
            g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
            mpris_fill_iface_props(piface, &b);
            GVariant *dict = g_variant_builder_end(&b);
            g_dbus_method_invocation_return_value(inv, g_variant_new_tuple(&dict, 1));
            g_variant_unref(dict);
            return;
        }
        if (g_strcmp0(method, "Set") == 0) {   /* all our properties are read-only */
            const char *piface, *pname; GVariant *v;
            g_variant_get(params, "(ss@v)", &piface, &pname, &v);
            g_variant_unref(v);
            g_dbus_method_invocation_return_error(inv, G_DBUS_ERROR,
                G_DBUS_ERROR_ACCESS_DENIED, "Read-only properties");
            return;
        }
    }

    /* ---- org.mpris.MediaPlayer2 (root) ---- */
    if (g_strcmp0(iface, "org.mpris.MediaPlayer2") == 0) {
        if (g_strcmp0(method, "Raise") == 0) {
            gtk_widget_show_all(window);
            gtk_window_present(GTK_WINDOW(window));
            g_dbus_method_invocation_return_value(inv, NULL);
            return;
        }
        if (g_strcmp0(method, "Quit") == 0) {
            gtk_main_quit();
            g_dbus_method_invocation_return_value(inv, NULL);
            return;
        }
    }

    /* ---- org.mpris.MediaPlayer2.Player ---- */
    if (g_strcmp0(iface, "org.mpris.MediaPlayer2.Player") == 0) {
        if (g_strcmp0(method, "Play") == 0)      run_page_js(JS_PLAY);
        else if (g_strcmp0(method, "Pause") == 0) run_page_js(JS_PAUSE);
        else if (g_strcmp0(method, "PlayPause") == 0) run_page_js(JS_TOGGLE_PLAY);
        else if (g_strcmp0(method, "Stop") == 0) { run_page_js(JS_PAUSE); }
        /* Next / Previous: nothing to skip in WhatsApp -> no-op */
        g_dbus_method_invocation_return_value(inv, NULL);
        return;
    }

    g_dbus_method_invocation_return_error(inv, G_DBUS_ERROR,
        G_DBUS_ERROR_UNKNOWN_METHOD, "Unknown method %s.%s", iface, method);
}

static void on_mpris_name_acquired(GDBusConnection *conn, const char *name, gpointer d)
{
    (void)name; (void)d;
    GError *err = NULL;
    GDBusNodeInfo *info = g_dbus_node_info_new_for_xml(MPRIS_INTROSPECTION, &err);
    if (!info) { g_warning("MPRIS introspection parse failed: %s", err ? err->message : "?"); if (err) g_error_free(err); return; }

    GDBusInterfaceVTable vt = { mpris_method_call, NULL, NULL, {0} };
    for (unsigned i = 0; info->interfaces[i]; i++) {
        g_dbus_connection_register_object(conn, MPRIS_OBJ_PATH,
                                          info->interfaces[i], &vt, NULL, NULL, &err);
        if (err) { g_warning("MPRIS register failed: %s", err->message); g_clear_error(&err); }
    }
    session_conn = conn;
    g_timeout_add_seconds(POLL_SECONDS, poll_timer, NULL);
}

static void on_mpris_name_lost(GDBusConnection *conn, const char *name, gpointer d)
{
    (void)conn; (void)d;
    if (!g_getenv("WW_MULTI")) {
        g_printerr("Another WhatsApp Web Wrapper instance is already running.\n");
        gtk_main_quit();
    } else {
        g_warning("Lost bus name %s - continuing without MPRIS.", name);
    }
}

static void setup_mpris(void)
{
    g_bus_own_name(G_BUS_TYPE_SESSION, MPRIS_BUS_NAME,
                   G_BUS_NAME_OWNER_FLAGS_NONE,
                   NULL,                    /* bus acquired  */
                   on_mpris_name_acquired,  /* name acquired  */
                   on_mpris_name_lost,      /* name lost      */
                   NULL, NULL);
}

/* ================================================================= */
/* UI construction                                                    */
/* ================================================================= */

static GtkWidget *build_ui(void)
{
    window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(window), "WhatsApp Web");
    gtk_window_set_default_size(GTK_WINDOW(window), 1000, 720);
    g_signal_connect(window, "destroy",      G_CALLBACK(on_destroy),      NULL);
    g_signal_connect(window, "delete-event", G_CALLBACK(on_delete_event), NULL);

    /* header bar */
    GtkWidget *header = gtk_header_bar_new();
    gtk_header_bar_set_show_close_button(GTK_HEADER_BAR(header), TRUE);
    gtk_window_set_titlebar(GTK_WINDOW(window), header);

    GtkWidget *back_btn   = gtk_button_new_from_icon_name("go-previous-symbolic", GTK_ICON_SIZE_BUTTON);
    GtkWidget *fwd_btn    = gtk_button_new_from_icon_name("go-next-symbolic",     GTK_ICON_SIZE_BUTTON);
    GtkWidget *reload_btn = gtk_button_new_from_icon_name("view-refresh-symbolic",GTK_ICON_SIZE_BUTTON);
    GtkWidget *mdir_btn   = gtk_button_new_from_icon_name("folder-symbolic",     GTK_ICON_SIZE_BUTTON);
    gtk_widget_set_tooltip_text(back_btn, "Back");
    gtk_widget_set_tooltip_text(fwd_btn, "Forward");
    gtk_widget_set_tooltip_text(reload_btn, "Reload");
    gtk_widget_set_tooltip_text(mdir_btn,
        media_dir ? media_dir : "Choose where downloaded media is saved");
    g_signal_connect(mdir_btn, "clicked", G_CALLBACK(on_btn_media_dir), NULL);
    g_signal_connect(back_btn,   "clicked", G_CALLBACK(on_btn_back),   NULL);
    g_signal_connect(fwd_btn,    "clicked", G_CALLBACK(on_btn_fwd),    NULL);
    g_signal_connect(reload_btn, "clicked", G_CALLBACK(on_btn_reload), NULL);

    title_label = GTK_LABEL(gtk_label_new("WhatsApp Web"));
    gtk_label_set_ellipsize(title_label, PANGO_ELLIPSIZE_END);
    gtk_widget_set_hexpand(GTK_WIDGET(title_label), TRUE);

    gtk_header_bar_pack_start(GTK_HEADER_BAR(header), back_btn);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(header), fwd_btn);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(header), reload_btn);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(header), mdir_btn);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(header), GTK_WIDGET(title_label));

    /* persistent WebKit context */
    gchar *data_dir = NULL;
    ensure_profile_dir(&data_dir);
    WebKitWebsiteDataManager *manager =
        webkit_website_data_manager_new("base-data-directory", data_dir, NULL);
    g_free(data_dir);
    WebKitWebContext *context = webkit_web_context_new_with_website_data_manager(manager);
    /* NB: deliberately keep manager+context referenced for the whole
     * lifetime of the process - early unrefs trigger over-refcount
     * warnings inside WebKit internals on some versions. */

    /* redirect every download into the configured media folder */
    g_signal_connect(context, "download-started",
                     G_CALLBACK(on_download_started), NULL);

    web_view = WEBKIT_WEB_VIEW(webkit_web_view_new_with_context(context));

    /* engine settings for WhatsApp Web */
    WebKitSettings *s = webkit_web_view_get_settings(web_view);
    webkit_settings_set_enable_javascript(s, TRUE);
    webkit_settings_set_enable_developer_extras(s, TRUE);
    webkit_settings_set_media_playback_requires_user_gesture(s, FALSE);
    webkit_settings_set_enable_mediasource(s, TRUE);
    webkit_settings_set_enable_smooth_scrolling(s, TRUE);

    /* signals */
    g_signal_connect(web_view, "notify::title",      G_CALLBACK(on_title_changed),     NULL);
    g_signal_connect(web_view, "load-failed",        G_CALLBACK(on_load_failed),       NULL);
    g_signal_connect(web_view, "decide-policy",      G_CALLBACK(on_decide_policy),     NULL);
    g_signal_connect(web_view, "permission-request", G_CALLBACK(on_permission_request),NULL);

    gtk_container_add(GTK_CONTAINER(window), GTK_WIDGET(web_view));
    webkit_web_view_load_uri(web_view, WHATSAPP_URL);
    return window;
}

int main(int argc, char **argv)
{
    /* Parse --media-dir=DIR / --media-dir DIR before gtk_init eats argv.
     * Env fallback: WW_MEDIA_DIR (tilde is expanded). */
    for (int i = 1; i < argc; i++) {
        if (g_str_has_prefix(argv[i], "--media-dir=")) {
            apply_media_dir(argv[i] + strlen("--media-dir="));
        } else if (strcmp(argv[i], "--media-dir") == 0 || strcmp(argv[i], "-M") == 0) {
            if (i + 1 < argc) apply_media_dir(argv[++i]);
            else g_warning("%s needs a directory argument", argv[i]);
        }
    }
    if (!media_dir) {
        const char *env = g_getenv("WW_MEDIA_DIR");
        if (env && *env) {
            apply_media_dir(env);                   /* env var beats config */
        } else {
            gchar *saved = load_saved_media_dir(); /* UI-persisted choice */
            if (saved && *saved) { apply_media_dir(saved); g_free(saved); }
        }
    }

    gtk_init(&argc, &argv);
    install_noise_filter();
    build_ui();
    setup_tray();
    setup_mpris();
    gtk_widget_show_all(window);
    gtk_main();
    if (tray_icon) g_object_unref(tray_icon);
    return 0;
}
