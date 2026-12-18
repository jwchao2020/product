"""Native GTK target for an isolated 1280x720 Wayland session."""
import gi
gi.require_version("Gtk", "3.0")
gi.require_version("Gdk", "3.0")
from gi.repository import Gdk, Gtk

window = Gtk.Window(title="TailRemote GNOME test")
window.fullscreen()
area = Gtk.DrawingArea()
area.set_can_focus(True)
area.add_events(Gdk.EventMask.BUTTON_PRESS_MASK | Gdk.EventMask.SCROLL_MASK |
                Gdk.EventMask.SMOOTH_SCROLL_MASK | Gdk.EventMask.BUTTON_RELEASE_MASK)
window.add(area)
clicked = False
typed = ""


def draw(widget, cr):
    cr.set_source_rgb(*((0.06, 0.88, 0.20) if clicked else (0.94, 0.08, 0.20)))
    cr.paint()


def button(widget, event):
    global clicked
    print("button", event.button, round(event.x), round(event.y), flush=True)
    if event.button == 1:
        clicked = True
        widget.grab_focus()
        widget.queue_draw()
    return True


def key(widget, event):
    global typed
    if event.string in ("A", "7"):
        typed += event.string
        if typed == "A7":
            print("text A7", flush=True)
    return True


area.connect("draw", draw)
area.connect("button-press-event", button)
area.connect("scroll-event", lambda w, e: print("wheel", flush=True))
window.connect("key-press-event", key)
window.connect("key-release-event", lambda w, e: print("release", e.hardware_keycode, flush=True))
window.show_all()
area.grab_focus()
Gtk.main()
