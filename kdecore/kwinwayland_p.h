/* This file is part of the KDE libraries
    Copyright (C) 2026 The KDE3 revival project

    This library is free software; you can redistribute it and/or
    modify it under the terms of the GNU Library General Public
    License as published by the Free Software Foundation; either
    version 2 of the License, or (at your option) any later version.

    This library is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
    Library General Public License for more details.

    You should have received a copy of the GNU Library General Public License
    along with this library; see the file COPYING.LIB.  If not, write to
    the Free Software Foundation, Inc., 51 Franklin Street, Fifth Floor,
    Boston, MA 02110-1301, USA.
*/

#ifndef KWINWAYLAND_P_H
#define KWINWAYLAND_P_H

/*
 KWin and KWinModule on kwin_wayland (KDE 3's own compositor): the window
 list, the desktops and the window manager's requests through kde3_wm_v1
 (kde3-shell-v1.xml), where X11 had the root window's and the windows'
 NETWM properties.  Internal: kwin.cpp and kwinmodule.cpp use it when
 KApplication::isWayland() and the compositor offers kde3_wm_v1.

 Ids are kwin_wayland's (kde3_window_v1.id); a window of this application
 is also found by its own WId (Qt's QWidget::winId()), which Qt maps to
 the compositor's id (kde3_toplevel_v1.window_id).

 The objects live on Qt's default event queue, so Qt's event loop
 dispatches them; only the first state is read at once (a private queue,
 as KWinModule's constructor reads the root window on X11).
*/

#include <qobject.h>
#include <qrect.h>
#include <qstring.h>
#include <qstringlist.h>
#include <qvaluelist.h>
#include <qptrlist.h>
#include <qmap.h>
#include <qcstring.h>
#include <qwindowdefs.h>

#include "netwm_def.h"

struct wl_display;
struct wl_registry;
struct wl_array;
struct kde3_wm_v1;
struct kde3_window_v1;

class KWinWaylandBackend : public QObject
{
    Q_OBJECT
public:
    // NULL: not on Wayland, or the compositor has no kde3_wm_v1
    static KWinWaylandBackend* self();

    struct Window {
        Window();
        WId id;
        kde3_window_v1* proxy;
        QString title;
        QCString appId;
        int pid;
        unsigned int type, states; // kde3-shell's
        int desktop; // -1: all desktops
        QRect geometry, frame;
        WId transientFor;
        int strut[ 12 ]; // _NET_WM_STRUT_PARTIAL: left, right, top, bottom: width, start, end
        bool hasStrut() const { return strut[ 0 ] > 0 || strut[ 3 ] > 0 || strut[ 6 ] > 0 || strut[ 9 ] > 0; }
        bool announced; // windowAdded() emitted
        unsigned long dirty[ 2 ]; // NET::Property, NET::Property2 since the last done
    };

    // the window with this id, or this application's own WId; NULL if none
    const Window* window( WId w ) const;
    // the compositor's id of w (own WIds translated); 0 if not known
    WId toId( WId w ) const;

    const QValueList<WId>& windows() const { return list; }
    const QValueList<WId>& stackingOrder() const { return stacking; }
    WId activeWindow() const { return active; }
    int numberOfDesktops() const { return count; }
    int currentDesktop() const { return current; }
    QString desktopName( int desktop ) const;
    // _NET_WORKAREA of a desktop; null if kwin_wayland sends none
    QRect workArea( int desktop ) const;
    // x, y, width, height and the desktop of each output (_KDE_NET_SCREEN_DESKTOPS)
    const QValueList<int>& screenDesktops() const { return screens; }
    // each output switches its own desktop (kwin_wayland's PerMonitor;
    // a version 2 kde3_wm_v1 does not say: true)
    bool desktopsPerOutput() const { return per_output; }

    // NET::States <-> kde3-shell's states
    static unsigned long netState( unsigned int states );
    static unsigned int shellStates( unsigned long netStates );
    static NET::WindowType netType( unsigned int type );
    static unsigned int shellType( NET::WindowType type );

    // the requests of KWin's static functions.  For a top-level of this
    // application (its WId) the type and the states it may set itself
    // (above, below, skip taskbar/pager, sticky, attention, modal) go
    // through Qt (kde3_toplevel_v1, kept while it lives, as X11 keeps
    // properties); a desktop or another state asked before kwin_wayland
    // lists the window waits until it does
    void setType( WId w, NET::WindowType type );
    void requestStates( WId w, unsigned long netStates, unsigned long netMask );
    void requestDesktop( WId w, int desktop ); // -1: all desktops
    // KWin::setExtendedStrut() of a top-level of ours (through Qt)
    void setStrut( WId w, const int* strut );

    // the window manager's requests (flushed at once)
    void activate( WId w );
    void close( WId w );
    void setStates( WId w, unsigned int states, unsigned int mask );
    void setDesktop( WId w, int desktop );
    void raise( WId w );
    void lower( WId w );
    void setCurrentDesktop( int desktop );
    void setOutputDesktop( int desktop, const QPoint& p );
    void setDesktopName( int desktop, const QString& name );
    void setNumberOfDesktops( int count );

signals:
    void windowAdded( WId );
    void windowRemoved( WId );
    void windowChanged( WId );
    void windowChanged( WId, unsigned int );
    void windowChanged( WId, const unsigned long* );
    void activeWindowChanged( WId );
    void currentDesktopChanged( int );
    void numberOfDesktopsChanged( int );
    void desktopNamesChanged();
    void stackingOrderChanged();
    void screenDesktopsChanged();
    void workAreaChanged();
    void strutChanged();

public: // for the listeners
    void globalAdded( wl_registry* registry, unsigned int name, const char* iface, unsigned int version );
    void newWindow( kde3_window_v1* proxy );
    Window* windowOf( kde3_window_v1* proxy );
    void windowDone( Window* w );
    void windowClosed( Window* w );
    void rootDone();
    // what changed since the last done (the root's)
    int new_count, new_current;
    QStringList new_names;
    QValueList<int> new_screens;
    int new_per_output; // -1: not sent
    WId new_active;
    QValueList<WId> new_stacking;
    QValueList<QRect> new_areas;
    bool names_changed, screens_changed, stacking_changed, areas_changed;

private:
    KWinWaylandBackend( wl_display* display );
    ~KWinWaylandBackend();
    bool connected() const { return wm != NULL; }
    void flush();
    kde3_window_v1* proxyOf( WId w ) const;
    static bool isOwn( WId w );
    struct Pending {
        Pending() : desktop( 0 ), states( 0 ), mask( 0 ) {}
        int desktop; // 0: none
        unsigned int states, mask;
    };
    QMap< WId, Pending > pending; // by this application's own WId
    // this application's own WIds -> the compositor's ids, kept from the
    // window's hide until kwin_wayland closes it (as an X11 WId stays valid
    // after an unmap): KWinModule::workArea( exclude ) still excludes it
    mutable QMap< WId, WId > own;
    void learnOwn( Window* w );
    void applyPending( Window* w );

    wl_display* display;
    kde3_wm_v1* wm;
    QPtrList<Window> all; // by arrival
    QValueList<WId> list, stacking;
    WId active;
    int count, current;
    QStringList names;
    QValueList<int> screens;
    bool per_output;
    QValueList<QRect> areas; // by desktop, from 1
};

#endif
