"""hyenaos_common — shared by the HyenaOS system apps (System Settings, App
Store): the client of hyena-admind and the administrator-password sheet."""
import json, os, socket, threading

import gi
gi.require_version("Gtk", "4.0")
gi.require_version("Adw", "1")
from gi.repository import Adw, GLib, Gtk

ADMIN_SOCK = "/run/hyena-admin.sock"
CONFIG = os.path.expanduser("~/.config/hyenaos")


class AdminError(Exception):
    def __init__(self, msg, need_auth=False):
        super().__init__(msg)
        self.need_auth = need_auth


class Admin:
    """A connection to hyena-admind.  Requests run on a worker thread; the
    callbacks are called on the GTK main loop."""

    def __init__(self):
        self.sock = None
        self.lock = threading.Lock()

    def _connect(self):
        if self.sock is None:
            s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            s.connect(ADMIN_SOCK)
            self.sock, self.rfile = s, s.makefile("rb")

    def call(self, req, on_progress=None):
        """Blocking call; returns the final reply (raises AdminError)."""
        with self.lock:
            try:
                self._connect()
                self.sock.sendall((json.dumps(req) + "\n").encode())
                while True:
                    line = self.rfile.readline()
                    if not line:
                        raise AdminError("the administration service closed the connection")
                    msg = json.loads(line)
                    if "progress" in msg:
                        if on_progress:
                            GLib.idle_add(on_progress, msg["progress"])
                        continue
                    if not msg.get("ok"):
                        raise AdminError(msg.get("error", "failed"), bool(msg.get("auth")))
                    return msg
            except OSError as e:
                self.sock = None
                raise AdminError(f"the administration service is not running ({e.strerror})")

    def call_async(self, req, done, on_progress=None):
        def work():
            try:
                r, err = self.call(req, on_progress), None
            except AdminError as e:
                r, err = None, e
            GLib.idle_add(done, r, err)
        threading.Thread(target=work, daemon=True).start()


def ask_password(parent, admin, reason, then):
    """The administrator-password sheet; calls then() once authenticated."""
    dlg = Adw.AlertDialog(heading="Administrator Password",
                          body=f"{reason}\nEnter your password to allow this.")
    box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=6)
    entry = Gtk.PasswordEntry(show_peek_icon=True, activates_default=True)
    entry.set_property("placeholder-text", "Password")
    err = Gtk.Label(css_classes=["error"], visible=False, wrap=True)
    box.append(entry); box.append(err)
    dlg.set_extra_child(box)
    dlg.add_response("cancel", "Cancel")
    dlg.add_response("ok", "Allow")
    dlg.set_response_appearance("ok", Adw.ResponseAppearance.SUGGESTED)
    dlg.set_default_response("ok")
    dlg.set_close_response("cancel")

    def on_response(d, resp):
        if resp != "ok":
            return
        pw = entry.get_text()

        def done(r, e):
            if e:
                err.set_text(str(e)); err.set_visible(True)
                entry.set_text("")
                dlg.present(parent)                    # ask again, typing goes to the field
                GLib.idle_add(entry.grab_focus)
            else:
                then()
        admin.call_async({"op": "auth", "password": pw}, done)

    dlg.connect("response", on_response)
    dlg.present(parent)
    entry.grab_focus()


def with_admin(parent, admin, reason, req, done, on_progress=None):
    """Runs a privileged request, asking for the password when needed."""
    def attempt(retry):
        def finished(r, e):
            if e and e.need_auth and retry:
                ask_password(parent, admin, reason, lambda: attempt(False))
            else:
                done(r, e)
        admin.call_async(req, finished, on_progress)
    attempt(True)


CSS = """
.accent-dot { min-width: 26px; min-height: 26px; border-radius: 13px; padding: 0; }
.accent-dot.selected { box-shadow: 0 0 0 3px alpha(@window_fg_color, .35); }
.wallpaper { border-radius: 10px; }
.wallpaper-selected { outline: 3px solid @accent_bg_color; outline-offset: 2px; border-radius: 10px; }
.app-icon-large { -gtk-icon-size: 64px; }
.store-card { padding: 14px; border-radius: 14px; }
.hero { font-size: 26px; font-weight: 800; }
"""


ACCENTS = {"blue": "#0A84FF", "purple": "#BF5AF2", "pink": "#FF375F", "red": "#FF453A", "orange": "#FF9F0A",
           "yellow": "#FFD60A", "green": "#30D158", "graphite": "#8E8E93"}
_accent_provider = None
_settings_mtime = 0


def apply_desktop_style():
    """The desktop's appearance (light/dark) and accent colour, in this app."""
    global _accent_provider
    from gi.repository import Gdk
    cfg = read_settings()
    dark = cfg.get("appearance", "dark") != "light"
    Adw.StyleManager.get_default().set_color_scheme(Adw.ColorScheme.FORCE_DARK if dark else Adw.ColorScheme.FORCE_LIGHT)
    rgb = ACCENTS.get(cfg.get("accent", "blue"), ACCENTS["blue"])
    fg = "#1d1d1f" if cfg.get("accent") == "yellow" else "#ffffff"
    css = (f":root {{ --accent-bg-color: {rgb}; --accent-color: {rgb}; --accent-fg-color: {fg}; }}\n"
           f"@define-color accent_bg_color {rgb};\n@define-color accent_color {rgb};\n@define-color accent_fg_color {fg};\n")
    if _accent_provider is None:
        _accent_provider = Gtk.CssProvider()
        Gtk.StyleContext.add_provider_for_display(Gdk.Display.get_default(), _accent_provider, Gtk.STYLE_PROVIDER_PRIORITY_APPLICATION + 1)
    _accent_provider.load_from_string(css)


_listeners = []


def on_settings_changed(fn):
    """Calls fn(settings) whenever the desktop settings change (any writer)."""
    _listeners.append(fn)


def _watch_settings():
    global _settings_mtime
    try:
        m = os.stat(os.path.join(CONFIG, "settings")).st_mtime
    except OSError:
        m = 0
    if m != _settings_mtime:
        _settings_mtime = m
        apply_desktop_style()
        cfg = read_settings()
        for fn in _listeners:
            fn(cfg)
    return True


def install_css():
    p = Gtk.CssProvider()
    p.load_from_string(CSS)
    from gi.repository import Gdk
    Gtk.StyleContext.add_provider_for_display(Gdk.Display.get_default(), p, Gtk.STYLE_PROVIDER_PRIORITY_APPLICATION)
    _watch_settings()
    # follow the desktop's settings as they change (GFileMonitor: inotify)
    from gi.repository import Gio
    global _monitor
    os.makedirs(CONFIG, exist_ok=True)
    _monitor = Gio.File.new_for_path(CONFIG).monitor_directory(Gio.FileMonitorFlags.WATCH_MOVES, None)
    _monitor.set_rate_limit(200)
    _monitor.connect("changed", lambda m, f, o, ev: f.get_basename() == "settings" and _watch_settings())


def read_settings():
    d = {}
    try:
        with open(os.path.join(CONFIG, "settings")) as f:
            for line in f:
                if "=" in line and not line.startswith("#"):
                    k, v = line.rstrip("\n").split("=", 1)
                    d[k] = v
    except OSError:
        pass
    return d


def write_settings(d):
    os.makedirs(CONFIG, exist_ok=True)
    path = os.path.join(CONFIG, "settings")
    with open(path + ".new", "w") as f:
        f.write("# HyenaOS desktop settings (System Settings writes this file)\n")
        for k, v in d.items():
            f.write(f"{k}={v}\n")
    os.replace(path + ".new", path)
