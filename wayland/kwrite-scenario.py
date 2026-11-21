"""KWrite on a headless GNOME Shell, natively on Wayland or on X11 (rootful
Xwayland inside the compositor), driven like a user would.  Runs under the
Qt tooling (kde3-qt, wayland/test/run-headless.sh: wldrive.py, RemoteDesktop
input, Shell screenshots):
   run-headless.sh [--xwayland :84] kwrite-scenario.py <prefix> <shotdir> wayland|x11 [section...]
Sections: start type menu save find replace clipboard open close (all by
default).  Prints PASS/FAIL per check; screenshots go to <shotdir>.  The KDE
environment is temporary (kde-env.sh); checks read the files KWrite saves."""
import os, re, shutil, subprocess, sys, time
from wldrive import App, Driver, check

HERE = os.path.dirname(os.path.abspath(__file__))
PREFIX, SHOTS, PLAT = sys.argv[1], sys.argv[2], sys.argv[3]
SECTIONS = sys.argv[4:] or ['start', 'type', 'menu', 'save', 'find', 'replace',
                            'clipboard', 'open', 'close']
os.makedirs(SHOTS, exist_ok=True)
fails = 0

def ok(cond, what):
    global fails
    if not check(cond, '%s: %s' % (PLAT, what)):
        fails += 1
    return cond

def got(app, pattern, timeout=3.0):
    try:
        return app.expect(pattern, timeout)
    except AssertionError as e:
        print('   ', str(e).splitlines()[0])
        return None

def shot(name):
    d.screenshot(os.path.join(SHOTS, '%s-%s.png' % (PLAT, name)))

def kde_env():
    """The variables kde-env.sh sets, for this process and its children."""
    out = subprocess.run(['bash', '-c', 'KDE3_PREFIX=%s; . %s/kde-env.sh; env -0' % (PREFIX, HERE)],
                         capture_output=True, check=True).stdout.decode()
    return dict(kv.split('=', 1) for kv in out.split('\0') if '=' in kv)

def read(path):
    try:
        with open(path, encoding='utf-8') as f:
            return f.read()
    except OSError:
        return None

def wait_for(cond, timeout=5.0):
    end = time.time() + timeout
    while time.time() < end:
        r = cond()
        if r:
            return r
        time.sleep(0.1)
    return cond()

def maps(app, since):
    """New top-level windows since a log mark (Wayland: QT_WAYLAND_DEBUG)."""
    return len(re.findall(r'map toplevel', app.text()[since:]))

# ---------------------------------------------------------------------------
env = kde_env()
KW = env['KWTMP']
for sub in ('home', 'tmp', 'var'):          # a fresh KDE home for every run
    shutil.rmtree(os.path.join(KW, sub), ignore_errors=True)
env = kde_env()
env.update({'LANG': 'ro_RO.UTF-8', 'LC_ALL': 'ro_RO.UTF-8', 'QT_WAYLAND_DEBUG': '1',
            'QT3_PLATFORM': PLAT})
if PLAT == 'wayland':
    env['DISPLAY'] = ''
os.environ.update(env)
if PLAT == 'wayland':
    os.environ.pop('DISPLAY', None)
DOC = os.path.join(KW, 'doc-%s.txt' % PLAT)
OPENME = os.path.join(KW, 'deschide-%s.txt' % PLAT)
for f in (DOC, OPENME):
    if os.path.exists(f):
        os.unlink(f)
with open(OPENME, 'w', encoding='utf-8') as f:
    f.write('Fișier existent: țară, câine, încă.\n')

d = Driver()
time.sleep(3)
d.key('Escape')                 # the overview GNOME Shell shows at start
time.sleep(1)
subprocess.run(['gsettings', 'set', 'org.gnome.desktop.input-sources', 'sources',
                "[('xkb', 'ro')]"], check=False)
time.sleep(1.5)

# kbuildsycoca first: KWrite would start kdeinit (dcopserver, klauncher, kded)
# itself, but the first database build takes a while
r = subprocess.run(['kbuildsycoca', '--noincremental'], capture_output=True)
ok(r.returncode == 0, 'kbuildsycoca')

def leave_overview():
    """GNOME Shell shows its overview when the first window of the session
    maps (and on other occasions): input goes to its search until it is
    left."""
    import dbus
    for i in range(6):
        try:
            sh = d.bus.get_object('org.gnome.Shell', '/org/gnome/Shell')
            active = sh.Get('org.gnome.Shell', 'OverviewActive',
                            dbus_interface='org.freedesktop.DBus.Properties')
        except dbus.DBusException:
            return
        if not active:
            return
        d.key('Escape')
        time.sleep(1.0)

xoff = None
def x11_origin():
    """X11: the screen position of the Xwayland root (pointer query)."""
    from Xlib import display
    dp = display.Display(os.environ['DISPLAY'])
    d.move(640, 400)
    time.sleep(0.3)
    p = dp.screen().root.query_pointer()
    return (640 - p.root_x, 400 - p.root_y)

def x11_window():
    """X11: the KWrite top-level (root coordinates), from kwin's client list."""
    from Xlib import display, X
    dp = display.Display(os.environ['DISPLAY'])
    root = dp.screen().root
    prop = root.get_full_property(dp.intern_atom('_NET_CLIENT_LIST'), X.AnyPropertyType)
    for wid in (prop.value if prop else []):
        w = dp.create_resource_object('window', wid)
        try:
            cls = w.get_wm_class()
            g = w.get_geometry()
            t = root.translate_coords(w, 0, 0)
        except Exception:
            continue
        if cls and 'kwrite' in cls:
            return (t.x, t.y, g.width, g.height)
    return None

wm = None
if PLAT == 'x11':
    # a window manager for the X server: KWin of the same build (X11 path
    # of the same kdelibs; NETWM, focus, transients)
    wm = App(['kwin'], log='kwin-x11.log')
    time.sleep(3)

WRAP = os.environ.get('KWRITE_WRAP', '').split()   # e.g. 'gdb -batch -ex run -ex bt --args'
app = App(WRAP + ['kwrite', '--nocrashhandler'], log='kwrite-%s.log' % PLAT)
origin = None
if 'start' in SECTIONS:
    if PLAT == 'wayland':
        ok(got(app, r'map toplevel', 30) is not None, 'KWrite maps its main window')
        # GNOME Shell may show its overview (the first window of the
        # session): the window gets no input until it is left
        for attempt in range(5):
            time.sleep(1.0)
            leave_overview()
            try:
                origin = d.locate(app, ((640, 400), (400, 300), (900, 500), (300, 250)))
                break
            except AssertionError as e:
                print('   (%s; Escape for the overview)' % e)
                d.key('Escape')
        ok(origin is not None, 'the pointer finds the window (wl_pointer.enter)')
    else:
        win = wait_for(x11_window, 30)
        ok(win is not None, 'KWrite maps its main window on the X server')
        time.sleep(2.0)
        leave_overview()
        xoff = x11_origin()
        origin = (xoff[0] + win[0], xoff[1] + win[1])
        print('X root at %d,%d, KWrite at %d,%d %dx%d' % ((xoff + win)))
    if origin is None:
        origin = (400, 300)
    print('window at %d,%d' % origin)
    leave_overview()
    d.click(origin[0] + 60, origin[1] + 330)      # into the editor: focus
    time.sleep(0.5)
    shot('01-start')

TEXT1 = 'Salut ăâîșț ĂÂÎȘȚ'
if 'type' in SECTIONS:
    d.type(TEXT1)
    d.key('Return')
    d.type('a doua linie: șină')
    d.key('Return')
    time.sleep(0.5)
    shot('02-typed')

if 'menu' in SECTIONS:
    mark = app.mark()
    d.key('alt+f')                       # &Fișier / &File
    time.sleep(1.0)
    if PLAT == 'wayland':
        ok(re.search(r'map popup', app.text()[mark:]) is not None,
           'Alt+F opens the File menu (xdg_popup)')
    shot('03-file-menu')
    d.key('Right')                       # the next menu (Edit)
    time.sleep(0.8)
    shot('04-edit-menu')
    d.key('Escape')
    d.key('Escape')
    time.sleep(0.5)
    # the menu bar with the mouse: the first item, right below the title
    mark = app.mark()
    mx, my = origin[0] + 25, origin[1] + (40 if PLAT == 'wayland' else 12)
    d.click(mx, my)
    time.sleep(1.0)
    if PLAT == 'wayland':
        ok(re.search(r'map popup', app.text()[mark:]) is not None,
           'a click on the menu bar opens a menu')
    shot('05-menu-click')
    d.key('Escape')
    time.sleep(0.5)

if 'save' in SECTIONS:
    mark = app.mark()
    d.key('ctrl+s')                       # a new document: KFileDialog
    time.sleep(3.0)
    if PLAT == 'wayland':
        ok(maps(app, mark) >= 1, 'Ctrl+S opens the save dialog (KFileDialog)')
    shot('06-save-dialog')
    d.type(DOC)
    time.sleep(0.5)
    d.key('Return')
    saved = wait_for(lambda: read(DOC), 8)
    ok(saved is not None, 'the document is saved where the dialog said (%s)' % DOC)
    ok(saved is not None and TEXT1 in saved, 'the file holds the diacritics, UTF-8 (%r)'
       % (saved[:60] if saved else None))
    time.sleep(1.0)
    shot('07-saved')

if 'find' in SECTIONS:
    mark = app.mark()
    d.key('ctrl+Home')
    d.key('ctrl+f')
    time.sleep(2.0)
    if PLAT == 'wayland':
        ok(maps(app, mark) >= 1, 'Ctrl+F opens the find dialog')
    d.type('șină')
    time.sleep(0.3)
    shot('08-find-dialog')
    d.key('Return')                       # Find: selects the match, closes
    time.sleep(1.5)
    # the selection is the match: overwrite it, then check through a save
    d.type('ȘINĂ')
    d.key('ctrl+s')
    s = wait_for(lambda: (read(DOC) or '') if 'ȘINĂ' in (read(DOC) or '') else None, 5)
    ok(s is not None and 'a doua linie: ȘINĂ' in s, 'find selected "șină" (typed over it, saved: %r)'
       % (read(DOC) or '')[-30:])
    shot('09-found')

if 'replace' in SECTIONS:
    mark = app.mark()
    d.key('ctrl+Home')
    d.key('ctrl+r')
    time.sleep(2.0)
    if PLAT == 'wayland':
        ok(maps(app, mark) >= 1, 'Ctrl+R opens the replace dialog')
    d.key('ctrl+a')
    d.type('Salut')
    d.key('alt+m')                        # "Replace&ment text"
    time.sleep(0.3)
    d.key('ctrl+a')
    d.type('Bună ziua')
    time.sleep(0.3)
    shot('10-replace-dialog')
    mark = app.mark()
    d.key('Return')                       # Replace ("Prompt on replace" is off)
    time.sleep(2.0)
    if PLAT == 'wayland':
        ok(maps(app, mark) >= 1, 'replace reports in a message box')
    shot('11-replace-done')
    d.key('Return')                       # OK
    time.sleep(1.0)
    d.key('ctrl+s')
    s = wait_for(lambda: (read(DOC) or '') if 'Bună ziua' in (read(DOC) or '') else None, 5)
    ok(s is not None and s.startswith('Bună ziua ăâîșț'), 'replace: "Salut" -> "Bună ziua" (saved: %r)'
       % (read(DOC) or '')[:30])
    shot('12-replaced')

# X11: the rootful Xwayland of the test has no clipboard bridge to Wayland
# (that is the job of the compositor's X window manager for rootless
# Xwayland), so the GNOME clipboard is tested on Wayland only
if 'clipboard' in SECTIONS and PLAT == 'wayland':
    gtk = App(['python3', os.path.join(HERE, 'gtkclip.py'), 'din GNOME: mătușă'], log='gtkclip-%s.log' % PLAT)
    got(gtk, 'GTK-STARTED', 10)
    time.sleep(1.5)
    shot('13-gtk-started')
    # where GNOME put the GTK window (its pointer enter)
    gpos = None
    for (x, y) in [(x, y) for y in (400, 330, 470, 260, 540) for x in (640, 520, 760)]:
        d.move(1, 1)
        time.sleep(0.1)
        since = gtk.mark()
        d.move(x, y)
        try:
            m = gtk.expect(r'GTK-ENTER (\d+) (\d+)', 0.7, since)
            gpos = (x - int(m.group(1)), y - int(m.group(2)))     # its origin
            break
        except AssertionError:
            continue
    ok(gpos is not None, 'found the GTK window')
    if gpos:
        # move it below KWrite by its header bar, so that both can be clicked
        d.drag(gpos[0] + 200, gpos[1] + 12, gpos[0] + 200, 700, steps=15)
        time.sleep(0.8)
        gpos = (gpos[0] + 200, 700 + 50)  # the entry, under the header bar
        shot('13-gtk-moved')
    # KWrite -> GTK: select the first line, copy; the GTK window reads the
    # clipboard when it gets the keyboard focus (Wayland offers it then)
    d.click(origin[0] + 60, origin[1] + 330)
    time.sleep(0.5)
    d.key('ctrl+Home')
    d.key('shift+End')
    d.key('ctrl+c')
    time.sleep(0.5)
    if gpos:
        gtk.mark()
        d.click(*gpos)
        m = got(gtk, r'GTK-CLIP: (.*)', 5)
        ok(m is not None and m.group(1).startswith('Bună ziua ăâîșț'),
           'copy in KWrite, the GTK window gets the text (%s)' % (m.group(1) if m else '-'))
        # GTK -> KWrite
        d.key('ctrl+a')
        d.key('ctrl+c')
        got(gtk, r'GTK-CLIP: din GNOME', 3)
        shot('14-gtk-copied')
        d.click(origin[0] + 60, origin[1] + 330)
        time.sleep(0.5)
        d.key('ctrl+End')
        d.key('ctrl+v')
        d.key('Return')
        time.sleep(0.5)
        d.key('ctrl+s')
        s = wait_for(lambda: (read(DOC) or '') if 'din GNOME' in (read(DOC) or '') else None, 5)
        ok(s is not None and 'din GNOME: mătușă' in s, 'paste in KWrite of the GTK text (saved: %r)'
           % (read(DOC) or '')[-30:])
        shot('15-pasted')
    gtk.close()
    time.sleep(0.5)

if 'open' in SECTIONS:
    mark = app.mark()
    d.click(origin[0] + 60, origin[1] + 330)
    time.sleep(0.3)
    d.key('ctrl+o')
    time.sleep(3.0)
    if PLAT == 'wayland':
        ok(maps(app, mark) >= 1, 'Ctrl+O opens the open dialog (KFileDialog)')
    shot('16-open-dialog')
    # the location field may hold the current file, selected or not (it is
    # filled when the listing ends, differently before and after the dialog
    # is active): select it all, as a user would
    d.key('ctrl+a')
    d.type(OPENME)
    time.sleep(0.3)
    shot('16-open-dialog-typed')
    d.key('Return')
    time.sleep(2.5)
    shot('17-opened')
    # KWrite opens it in a second window (the first one has a document with
    # a name): append and check through a save
    d.key('ctrl+End')
    d.type('Adăugat.')
    d.key('ctrl+s')
    s = wait_for(lambda: (read(OPENME) or '') if 'Adăugat.' in (read(OPENME) or '') else None, 5)
    ok(s is not None and s.startswith('Fișier existent: țară'), 'opened the file, edited, saved (%r)'
       % (read(OPENME) or '')[:60])

if 'close' in SECTIONS:
    d.type(' Nesalvat.')
    time.sleep(0.3)
    mark = app.mark()
    d.key('ctrl+q')
    time.sleep(2.0)
    if PLAT == 'wayland':
        ok(maps(app, mark) >= 1, 'quitting a modified document asks to save')
    shot('18-close-asks')
    d.key('Return')                       # the default: Save
    time.sleep(2.0)
    s = read(OPENME) or ''
    ok('Nesalvat.' in s, 'the answer saved the document (%r)' % s[-30:])
    shot('19-closed')
    if 'open' in SECTIONS:                # the first window, saved: quits
        d.key('ctrl+q')
    exited = wait_for(lambda: app.p.poll() is not None, 8)
    ok(exited, 'KWrite exits when its last window is closed')

app.close()
if wm:
    wm.close()
print('---- KWrite log: errors/warnings')
for l in app.text().splitlines():
    if re.search(r'crash|SIGSEGV|KCrash|ASSERT|X Error|segmentation', l, re.I):
        print('   ', l)
subprocess.run(['dcopquit', 'kded'], capture_output=True)
subprocess.run(['dcopserver_shutdown', '--wait'], capture_output=True, timeout=20)
print('FAILS: %d' % fails)
sys.exit(1 if fails else 0)
