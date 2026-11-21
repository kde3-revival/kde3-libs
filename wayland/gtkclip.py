"""A GTK 4 window with a text entry, the GNOME side of the clipboard tests
(kwrite-scenario.py).  Prints, for the harness:
  GTK-ENTER x y         pointer entered the window at x,y (window coordinates)
  GTK-CLIP: <text>      the clipboard changed and holds this text
  GTK-ENTRY: <text>     the entry's text changed"""
import sys
import gi
gi.require_version('Gtk', '4.0')
gi.require_version('Gdk', '4.0')
from gi.repository import Gtk, Gdk

def say(s):
    print(s, flush=True)

def on_activate(app):
    win = Gtk.ApplicationWindow(application=app, title='gtkclip')
    win.set_default_size(420, 80)
    entry = Gtk.Entry()
    entry.set_text(sys.argv[1] if len(sys.argv) > 1 else '')
    entry.set_margin_top(20); entry.set_margin_bottom(20)
    entry.set_margin_start(20); entry.set_margin_end(20)
    entry.connect('changed', lambda e: say('GTK-ENTRY: ' + e.get_text()))
    win.set_child(entry)
    motion = Gtk.EventControllerMotion()
    motion.connect('enter', lambda c, x, y: say('GTK-ENTER %d %d' % (x, y)))
    win.add_controller(motion)
    clip = win.get_display().get_clipboard()
    def got(c, res):
        try:
            say('GTK-CLIP: %s' % c.read_text_finish(res))
        except Exception as e:
            say('GTK-CLIP-ERROR: %s' % e)
    clip.connect('changed', lambda c: c.read_text_async(None, got))
    win.present()
    say('GTK-STARTED')

app = Gtk.Application(application_id='org.kde3.test.gtkclip')
app.connect('activate', on_activate)
app.run([sys.argv[0]])
