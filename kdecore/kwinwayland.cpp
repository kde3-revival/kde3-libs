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

#include "config.h"

#ifdef HAVE_WAYLAND_CLIENT

#include "kwinwayland_p.h"

#include <string.h>

#include <wayland-client.h>
#include "kde3-shell-v1-client-protocol.h"

#include <klocale.h>
#include "kapplication.h"

// Qt's Wayland back end (weak: a Qt without it, or X11, has none)
extern struct wl_display* qt_wayland_display() __attribute__((weak));
extern uint qt_wl_window_id( WId ) __attribute__((weak));
extern void qt_wl_set_window_hints( WId, int, uint, uint ) __attribute__((weak));
extern void qt_wl_set_window_strut( WId, const int* ) __attribute__((weak));

#include <qwidget.h>
#include <qwidgetlist.h>
#include <qapplication.h>
#include <unistd.h>

static KWinWaylandBackend* backend = NULL;
static bool backend_tried = false;

KWinWaylandBackend::Window::Window()
    : id( 0 ), proxy( NULL ), pid( 0 ), type( 0 ), states( 0 ), desktop( 1 ), transientFor( 0 ),
      announced( false )
{
    dirty[ 0 ] = dirty[ 1 ] = 0;
    memset( strut, 0, sizeof( strut ));
}

// ---------------------------------------------------------------- listeners

static KWinWaylandBackend::Window* win( void* data, kde3_window_v1* proxy )
{
    return static_cast< KWinWaylandBackend* >( data )->windowOf( proxy );
}

static void w_id( void* data, kde3_window_v1* proxy, uint32_t id )
{
    KWinWaylandBackend::Window* w = win( data, proxy );
    if( w != NULL )
        w->id = id;
}

static void w_title( void* data, kde3_window_v1* proxy, const char* title )
{
    KWinWaylandBackend::Window* w = win( data, proxy );
    if( w == NULL )
        return;
    w->title = QString::fromUtf8( title );
    w->dirty[ 0 ] |= NET::WMName | NET::WMVisibleName | NET::WMIconName | NET::WMVisibleIconName;
}

static void w_app_id( void* data, kde3_window_v1* proxy, const char* app_id )
{
    KWinWaylandBackend::Window* w = win( data, proxy );
    if( w == NULL )
        return;
    w->appId = app_id;
    w->dirty[ 1 ] |= NET::WM2WindowClass;
    w->dirty[ 0 ] |= NET::WMIcon; // KWin::icon() looks the icon up by it
}

static void w_pid( void* data, kde3_window_v1* proxy, int32_t pid )
{
    KWinWaylandBackend::Window* w = win( data, proxy );
    if( w == NULL )
        return;
    w->pid = pid;
    w->dirty[ 0 ] |= NET::WMPid;
}

static void w_type( void* data, kde3_window_v1* proxy, uint32_t type )
{
    KWinWaylandBackend::Window* w = win( data, proxy );
    if( w == NULL )
        return;
    w->type = type;
    w->dirty[ 0 ] |= NET::WMWindowType;
}

static void w_states( void* data, kde3_window_v1* proxy, uint32_t states )
{
    KWinWaylandBackend::Window* w = win( data, proxy );
    if( w == NULL )
        return;
    w->states = states;
    w->dirty[ 0 ] |= NET::WMState | NET::XAWMState;
}

static void w_desktop( void* data, kde3_window_v1* proxy, int32_t desktop )
{
    KWinWaylandBackend::Window* w = win( data, proxy );
    if( w == NULL )
        return;
    w->desktop = desktop;
    w->dirty[ 0 ] |= NET::WMDesktop;
}

static void w_geometry( void* data, kde3_window_v1* proxy, int32_t x, int32_t y, int32_t width, int32_t height,
    int32_t l, int32_t t, int32_t r, int32_t b )
{
    KWinWaylandBackend::Window* w = win( data, proxy );
    if( w == NULL )
        return;
    w->geometry.setRect( x, y, width, height );
    w->frame.setRect( x - l, y - t, width + l + r, height + t + b );
    w->dirty[ 0 ] |= NET::WMGeometry | NET::WMKDEFrameStrut;
}

static void w_transient_for( void* data, kde3_window_v1* proxy, uint32_t id )
{
    KWinWaylandBackend::Window* w = win( data, proxy );
    if( w == NULL )
        return;
    w->transientFor = id;
    w->dirty[ 1 ] |= NET::WM2TransientFor;
}

static void w_done( void* data, kde3_window_v1* proxy )
{
    KWinWaylandBackend::Window* w = win( data, proxy );
    if( w != NULL )
        static_cast< KWinWaylandBackend* >( data )->windowDone( w );
}

static void w_closed( void* data, kde3_window_v1* proxy )
{
    KWinWaylandBackend::Window* w = win( data, proxy );
    if( w != NULL )
        static_cast< KWinWaylandBackend* >( data )->windowClosed( w );
}

static void w_strut( void* data, kde3_window_v1* proxy, int32_t lw, int32_t ls, int32_t le,
    int32_t rw, int32_t rs, int32_t re, int32_t tw, int32_t ts, int32_t te, int32_t bw, int32_t bs, int32_t be )
{
    KWinWaylandBackend::Window* w = win( data, proxy );
    if( w == NULL )
        return;
    const int s[ 12 ] = { lw, ls, le, rw, rs, re, tw, ts, te, bw, bs, be };
    memcpy( w->strut, s, sizeof( s ));
    w->dirty[ 0 ] |= NET::WMStrut;
    w->dirty[ 1 ] |= NET::WM2ExtendedStrut;
}

static const kde3_window_v1_listener window_listener = {
    w_id, w_title, w_app_id, w_pid, w_type, w_states, w_desktop, w_geometry, w_transient_for,
    w_done, w_closed, w_strut
};

static KWinWaylandBackend* be( void* data )
{
    return static_cast< KWinWaylandBackend* >( data );
}

static void wm_number_of_desktops( void* data, kde3_wm_v1*, uint32_t count )
{
    be( data )->new_count = count;
}

static void wm_desktop_name( void* data, kde3_wm_v1*, uint32_t desktop, const char* name )
{
    KWinWaylandBackend* b = be( data );
    if( desktop < 1 || desktop > 100 )
        return;
    while( b->new_names.count() < desktop )
        b->new_names.append( QString::null );
    b->new_names[ desktop - 1 ] = QString::fromUtf8( name );
    b->names_changed = true;
}

static void wm_current_desktop( void* data, kde3_wm_v1*, uint32_t desktop )
{
    be( data )->new_current = desktop;
}

static void wm_screen_desktops( void* data, kde3_wm_v1*, wl_array* outputs )
{
    KWinWaylandBackend* b = be( data );
    b->new_screens.clear();
    const int32_t* v = static_cast< const int32_t* >( outputs->data );
    for( size_t i = 0; i + 5 <= outputs->size / sizeof( int32_t ); i += 5 )
        b->new_screens << v[ i ] << v[ i + 1 ] << v[ i + 2 ] << v[ i + 3 ] << v[ i + 4 ];
    b->screens_changed = true;
}

static void wm_active_window( void* data, kde3_wm_v1*, uint32_t id )
{
    be( data )->new_active = id;
}

static void wm_stacking_order( void* data, kde3_wm_v1*, wl_array* ids )
{
    KWinWaylandBackend* b = be( data );
    b->new_stacking.clear();
    const uint32_t* v = static_cast< const uint32_t* >( ids->data );
    for( size_t i = 0; i < ids->size / sizeof( uint32_t ); ++i )
        b->new_stacking.append( v[ i ] );
    b->stacking_changed = true;
}

static void wm_window( void* data, kde3_wm_v1*, kde3_window_v1* proxy )
{
    be( data )->newWindow( proxy );
}

static void wm_done( void* data, kde3_wm_v1* )
{
    be( data )->rootDone();
}

static void wm_work_area( void* data, kde3_wm_v1*, uint32_t desktop, int32_t x, int32_t y,
    int32_t width, int32_t height )
{
    KWinWaylandBackend* b = be( data );
    if( desktop < 1 || desktop > 100 )
        return;
    while( b->new_areas.count() < desktop )
        b->new_areas.append( QRect());
    b->new_areas[ desktop - 1 ] = QRect( x, y, width, height );
    b->areas_changed = true;
}

static void wm_desktops_per_output( void* data, kde3_wm_v1*, uint32_t per_output )
{
    be( data )->new_per_output = per_output != 0 ? 1 : 0;
}

static const kde3_wm_v1_listener wm_listener = {
    wm_number_of_desktops, wm_desktop_name, wm_current_desktop, wm_screen_desktops,
    wm_active_window, wm_stacking_order, wm_window, wm_done, wm_work_area,
    wm_desktops_per_output
};

static void registry_global( void* data, wl_registry* registry, uint32_t name, const char* iface,
    uint32_t version )
{
    be( data )->globalAdded( registry, name, iface, version );
}

static void registry_remove( void*, wl_registry*, uint32_t )
{
}

static const wl_registry_listener registry_listener = { registry_global, registry_remove };

// ---------------------------------------------------------------- the backend

KWinWaylandBackend* KWinWaylandBackend::self()
{
    if( backend_tried )
        return backend;
    // (asked again later when Qt isn't connected yet: before QApplication)
    if( !KApplication::isWayland() || &qt_wayland_display == NULL || qt_wayland_display() == NULL )
        return NULL;
    backend_tried = true;
    KWinWaylandBackend* b = new KWinWaylandBackend( qt_wayland_display() );
    if( !b->connected() ) {
        delete b;
        return NULL;
    }
    backend = b;
    return backend;
}

KWinWaylandBackend::KWinWaylandBackend( wl_display* d )
    : QObject( NULL, "kwin_wayland_backend" ), new_count( 0 ), new_current( 0 ), new_per_output( -1 ),
      new_active( 0 ),
      names_changed( false ), screens_changed( false ), stacking_changed( false ),
      areas_changed( false ),
      display( d ), wm( NULL ), active( 0 ), count( 1 ), current( 1 ), per_output( true )
{
    all.setAutoDelete( true );
    // the first state at once, on a queue of our own: Qt's events wait
    wl_event_queue* queue = wl_display_create_queue( display );
    wl_display* wrapper = static_cast< wl_display* >( wl_proxy_create_wrapper( display ));
    wl_proxy_set_queue( reinterpret_cast< wl_proxy* >( wrapper ), queue );
    wl_registry* registry = wl_display_get_registry( wrapper );
    wl_proxy_wrapper_destroy( wrapper );
    wl_registry_add_listener( registry, &registry_listener, this );
    wl_display_roundtrip_queue( display, queue );
    if( wm != NULL )
        wl_display_roundtrip_queue( display, queue ); // the windows, the desktops, done
    // from now on in Qt's event loop
    wl_registry_destroy( registry );
    if( wm != NULL ) {
        wl_proxy_set_queue( reinterpret_cast< wl_proxy* >( wm ), NULL );
        for( QPtrListIterator< Window > it( all ); it.current(); ++it )
            wl_proxy_set_queue( reinterpret_cast< wl_proxy* >( it.current()->proxy ), NULL );
    }
    wl_display_dispatch_queue_pending( display, queue ); // what came after the second roundtrip
    wl_event_queue_destroy( queue );
}

KWinWaylandBackend::~KWinWaylandBackend()
{
    for( QPtrListIterator< Window > it( all ); it.current(); ++it )
        if( it.current()->proxy != NULL )
            kde3_window_v1_destroy( it.current()->proxy );
    if( wm != NULL )
        kde3_wm_v1_destroy( wm );
}

void KWinWaylandBackend::globalAdded( wl_registry* registry, unsigned int name, const char* iface,
    unsigned int version )
{
    if( wm == NULL && strcmp( iface, kde3_wm_v1_interface.name ) == 0 ) {
        wm = static_cast< kde3_wm_v1* >( wl_registry_bind( registry, name, &kde3_wm_v1_interface,
            QMIN( version, 3u )));
        kde3_wm_v1_add_listener( wm, &wm_listener, this );
    }
}

void KWinWaylandBackend::newWindow( kde3_window_v1* proxy )
{
    Window* w = new Window;
    w->proxy = proxy;
    all.append( w );
    kde3_window_v1_add_listener( proxy, &window_listener, this );
}

KWinWaylandBackend::Window* KWinWaylandBackend::windowOf( kde3_window_v1* proxy )
{
    for( QPtrListIterator< Window > it( all ); it.current(); ++it )
        if( it.current()->proxy == proxy )
            return it.current();
    return NULL;
}

void KWinWaylandBackend::windowDone( Window* w )
{
    if( w->id == 0 )
        return;
    if( !w->announced ) {
        w->announced = true;
        w->dirty[ 0 ] = w->dirty[ 1 ] = 0;
        list.append( w->id );
        learnOwn( w );
        applyPending( w );
        emit windowAdded( w->id );
        if( w->hasStrut())
            emit strutChanged();
        return;
    }
    unsigned long dirty[ 2 ] = { w->dirty[ 0 ], w->dirty[ 1 ] };
    w->dirty[ 0 ] = w->dirty[ 1 ] = 0;
    if( dirty[ 0 ] == 0 && dirty[ 1 ] == 0 )
        return;
    const WId id = w->id;
    emit windowChanged( id );
    emit windowChanged( id, dirty );
    emit windowChanged( id, (unsigned int) dirty[ 0 ] );
    if( dirty[ 0 ] & ( NET::WMStrut | NET::WMDesktop ))
        emit strutChanged();
}

void KWinWaylandBackend::windowClosed( Window* w )
{
    const WId id = w->id;
    const bool announced = w->announced;
    const bool had_strut = w->hasStrut();
    kde3_window_v1_destroy( w->proxy );
    all.removeRef( w ); // (deletes it)
    for( QMap< WId, WId >::Iterator o = own.begin(); o != own.end(); ) {
        QMap< WId, WId >::Iterator next = o;
        ++next;
        if( o.data() == id )
            own.remove( o );
        o = next;
    }
    if( !announced )
        return;
    list.remove( id );
    stacking.remove( id );
    emit windowRemoved( id );
    if( had_strut )
        emit strutChanged();
}

void KWinWaylandBackend::rootDone()
{
    const int old_count = count, old_current = current;
    const WId old_active = active;
    if( new_count > 0 )
        count = new_count;
    if( new_current > 0 )
        current = new_current;
    active = new_active;
    bool names_now = names_changed;
    if( names_changed )
        names = new_names;
    bool screens_now = screens_changed;
    if( new_per_output != -1 && ( new_per_output != 0 ) != per_output ) {
        per_output = new_per_output != 0;
        screens_now = true;
    }
    new_per_output = -1;
    if( screens_changed )
        screens = new_screens;
    bool stacking_now = stacking_changed;
    if( stacking_changed )
        stacking = new_stacking;
    bool areas_now = areas_changed && areas != new_areas;
    if( areas_changed )
        areas = new_areas;
    names_changed = screens_changed = stacking_changed = areas_changed = false;
    if( count != old_count )
        emit numberOfDesktopsChanged( count );
    if( names_now )
        emit desktopNamesChanged();
    if( current != old_current )
        emit currentDesktopChanged( current );
    if( screens_now )
        emit screenDesktopsChanged();
    if( active != old_active )
        emit activeWindowChanged( active );
    if( stacking_now )
        emit stackingOrderChanged();
    if( areas_now )
        emit workAreaChanged();
}

QRect KWinWaylandBackend::workArea( int desktop ) const
{
    if( desktop >= 1 && desktop <= int( areas.count()))
        return areas[ desktop - 1 ];
    return QRect();
}

void KWinWaylandBackend::setStrut( WId w, const int* strut )
{
    if( isOwn( w ) && &qt_wl_set_window_strut != NULL )
        qt_wl_set_window_strut( w, strut );
}

QString KWinWaylandBackend::desktopName( int desktop ) const
{
    if( desktop >= 1 && desktop <= int( names.count()) && !names[ desktop - 1 ].isEmpty())
        return names[ desktop - 1 ];
    return i18n( "Desktop %1" ).arg( desktop );
}

WId KWinWaylandBackend::toId( WId w ) const
{
    if( w == 0 )
        return 0;
    for( QPtrListIterator< Window > it( all ); it.current(); ++it )
        if( it.current()->id == w )
            return w;
    // one of our own windows, by Qt's id
    if( &qt_wl_window_id != NULL ) {
        uint id = qt_wl_window_id( w );
        if( id != 0 ) {
            own[ w ] = id;
            return id;
        }
    }
    // hidden, still listed
    QMap< WId, WId >::ConstIterator o = own.find( w );
    return o != own.end() ? o.data() : 0;
}

const KWinWaylandBackend::Window* KWinWaylandBackend::window( WId w ) const
{
    const WId id = toId( w );
    if( id == 0 )
        return NULL;
    for( QPtrListIterator< Window > it( all ); it.current(); ++it )
        if( it.current()->id == id && it.current()->announced )
            return it.current();
    return NULL;
}

kde3_window_v1* KWinWaylandBackend::proxyOf( WId w ) const
{
    const Window* win = window( w );
    return win != NULL ? win->proxy : NULL;
}

unsigned long KWinWaylandBackend::netState( unsigned int s )
{
    unsigned long n = 0;
    if( s & KDE3_TOPLEVEL_V1_STATE_KEEP_ABOVE ) n |= NET::KeepAbove;
    if( s & KDE3_TOPLEVEL_V1_STATE_KEEP_BELOW ) n |= NET::KeepBelow;
    if( s & KDE3_TOPLEVEL_V1_STATE_SKIP_TASKBAR ) n |= NET::SkipTaskbar;
    if( s & KDE3_TOPLEVEL_V1_STATE_SKIP_PAGER ) n |= NET::SkipPager;
    if( s & KDE3_TOPLEVEL_V1_STATE_STICKY ) n |= NET::Sticky;
    if( s & KDE3_TOPLEVEL_V1_STATE_DEMANDS_ATTENTION ) n |= NET::DemandsAttention;
    if( s & KDE3_TOPLEVEL_V1_STATE_MODAL ) n |= NET::Modal;
    if( s & KDE3_TOPLEVEL_V1_STATE_MINIMIZED ) n |= NET::Hidden;
    if( s & KDE3_TOPLEVEL_V1_STATE_MAXIMIZED_VERT ) n |= NET::MaxVert;
    if( s & KDE3_TOPLEVEL_V1_STATE_MAXIMIZED_HORZ ) n |= NET::MaxHoriz;
    if( s & KDE3_TOPLEVEL_V1_STATE_FULLSCREEN ) n |= NET::FullScreen;
    if( s & KDE3_TOPLEVEL_V1_STATE_SHADED ) n |= NET::Shaded;
    return n;
}

unsigned int KWinWaylandBackend::shellStates( unsigned long n )
{
    unsigned int s = 0;
    if( n & NET::KeepAbove ) s |= KDE3_TOPLEVEL_V1_STATE_KEEP_ABOVE;
    if( n & NET::KeepBelow ) s |= KDE3_TOPLEVEL_V1_STATE_KEEP_BELOW;
    if( n & NET::SkipTaskbar ) s |= KDE3_TOPLEVEL_V1_STATE_SKIP_TASKBAR;
    if( n & NET::SkipPager ) s |= KDE3_TOPLEVEL_V1_STATE_SKIP_PAGER;
    if( n & NET::Sticky ) s |= KDE3_TOPLEVEL_V1_STATE_STICKY;
    if( n & NET::DemandsAttention ) s |= KDE3_TOPLEVEL_V1_STATE_DEMANDS_ATTENTION;
    if( n & NET::Hidden ) s |= KDE3_TOPLEVEL_V1_STATE_MINIMIZED;
    if( n & NET::MaxVert ) s |= KDE3_TOPLEVEL_V1_STATE_MAXIMIZED_VERT;
    if( n & NET::MaxHoriz ) s |= KDE3_TOPLEVEL_V1_STATE_MAXIMIZED_HORZ;
    if( n & NET::FullScreen ) s |= KDE3_TOPLEVEL_V1_STATE_FULLSCREEN;
    if( n & NET::Shaded ) s |= KDE3_TOPLEVEL_V1_STATE_SHADED;
    return s;
}

NET::WindowType KWinWaylandBackend::netType( unsigned int type )
{
    switch( type ) {
        case KDE3_TOPLEVEL_V1_WINDOW_TYPE_DIALOG: return NET::Dialog;
        case KDE3_TOPLEVEL_V1_WINDOW_TYPE_UTILITY: return NET::Utility;
        case KDE3_TOPLEVEL_V1_WINDOW_TYPE_TOOLBAR: return NET::Toolbar;
        case KDE3_TOPLEVEL_V1_WINDOW_TYPE_MENU: return NET::Menu;
        case KDE3_TOPLEVEL_V1_WINDOW_TYPE_SPLASH: return NET::Splash;
        case KDE3_TOPLEVEL_V1_WINDOW_TYPE_DESKTOP: return NET::Desktop;
        case KDE3_TOPLEVEL_V1_WINDOW_TYPE_DOCK: return NET::Dock;
        case KDE3_TOPLEVEL_V1_WINDOW_TYPE_NOTIFICATION: return NET::Notification;
        default: return NET::Normal;
    }
}

unsigned int KWinWaylandBackend::shellType( NET::WindowType type )
{
    switch( type ) {
        case NET::Dialog: return KDE3_TOPLEVEL_V1_WINDOW_TYPE_DIALOG;
        case NET::Utility: return KDE3_TOPLEVEL_V1_WINDOW_TYPE_UTILITY;
        case NET::Toolbar: return KDE3_TOPLEVEL_V1_WINDOW_TYPE_TOOLBAR;
        case NET::Menu: return KDE3_TOPLEVEL_V1_WINDOW_TYPE_MENU;
        case NET::Splash: return KDE3_TOPLEVEL_V1_WINDOW_TYPE_SPLASH;
        case NET::Desktop: return KDE3_TOPLEVEL_V1_WINDOW_TYPE_DESKTOP;
        case NET::Dock:
        case NET::TopMenu: return KDE3_TOPLEVEL_V1_WINDOW_TYPE_DOCK;
        case NET::Notification: return KDE3_TOPLEVEL_V1_WINDOW_TYPE_NOTIFICATION;
        default: return KDE3_TOPLEVEL_V1_WINDOW_TYPE_NORMAL;
    }
}

bool KWinWaylandBackend::isOwn( WId w )
{
    QWidget* widget = w != 0 ? QWidget::find( w ) : NULL;
    return widget != NULL && widget->isTopLevel();
}

// the states an application sets itself (kde3_toplevel_v1.set_states)
static const unsigned int app_states = KDE3_TOPLEVEL_V1_STATE_KEEP_ABOVE | KDE3_TOPLEVEL_V1_STATE_KEEP_BELOW
    | KDE3_TOPLEVEL_V1_STATE_SKIP_TASKBAR | KDE3_TOPLEVEL_V1_STATE_SKIP_PAGER | KDE3_TOPLEVEL_V1_STATE_STICKY
    | KDE3_TOPLEVEL_V1_STATE_DEMANDS_ATTENTION | KDE3_TOPLEVEL_V1_STATE_MODAL;

void KWinWaylandBackend::setType( WId w, NET::WindowType type )
{
    if( isOwn( w ) && &qt_wl_set_window_hints != NULL )
        qt_wl_set_window_hints( w, shellType( type ), 0, 0 );
}

void KWinWaylandBackend::requestStates( WId w, unsigned long netStates, unsigned long netMask )
{
    unsigned int states = shellStates( netStates ), mask = shellStates( netMask );
    if( isOwn( w ) && &qt_wl_set_window_hints != NULL ) {
        qt_wl_set_window_hints( w, -1, states & app_states, mask & app_states );
        states &= ~app_states;
        mask &= ~app_states;
        if( mask == 0 )
            return;
    }
    if( proxyOf( w ) != NULL )
        setStates( w, states, mask );
    else if( isOwn( w )) {
        Pending& p = pending[ w ];
        p.states = ( p.states & ~mask ) | ( states & mask );
        p.mask |= mask;
    }
}

void KWinWaylandBackend::requestDesktop( WId w, int desktop )
{
    if( proxyOf( w ) != NULL )
        setDesktop( w, desktop );
    else if( isOwn( w ))
        pending[ w ].desktop = desktop;
}

// a window listed now: which of our top-levels it is, if one
void KWinWaylandBackend::learnOwn( Window* w )
{
    if( &qt_wl_window_id == NULL || w->pid != getpid())
        return;
    QWidgetList* l = QApplication::topLevelWidgets();
    if( l == NULL )
        return;
    for( QWidgetListIt it( *l ); it.current(); ++it )
        if( qt_wl_window_id( it.current()->winId()) == w->id ) {
            own[ it.current()->winId() ] = w->id;
            break;
        }
    delete l;
}

// a window of ours listed now: what was asked before
void KWinWaylandBackend::applyPending( Window* w )
{
    if( pending.isEmpty() || &qt_wl_window_id == NULL )
        return;
    QMap< WId, Pending >::Iterator it = pending.begin();
    while( it != pending.end()) {
        QMap< WId, Pending >::Iterator next = it;
        ++next;
        if( QWidget::find( it.key()) == NULL )
            pending.remove( it ); // gone
        else if( qt_wl_window_id( it.key()) == w->id ) {
            if( it.data().desktop != 0 )
                kde3_window_v1_set_desktop( w->proxy, it.data().desktop );
            if( it.data().mask != 0 )
                kde3_window_v1_set_states( w->proxy, it.data().states, it.data().mask );
            flush();
            pending.remove( it );
        }
        it = next;
    }
}

void KWinWaylandBackend::flush()
{
    wl_display_flush( display );
}

void KWinWaylandBackend::activate( WId w )
{
    if( kde3_window_v1* p = proxyOf( w )) {
        kde3_window_v1_activate( p );
        flush();
    }
}

void KWinWaylandBackend::close( WId w )
{
    if( kde3_window_v1* p = proxyOf( w )) {
        kde3_window_v1_close( p );
        flush();
    }
}

void KWinWaylandBackend::setStates( WId w, unsigned int states, unsigned int mask )
{
    if( kde3_window_v1* p = proxyOf( w )) {
        kde3_window_v1_set_states( p, states, mask );
        flush();
    }
}

void KWinWaylandBackend::setDesktop( WId w, int desktop )
{
    if( kde3_window_v1* p = proxyOf( w )) {
        kde3_window_v1_set_desktop( p, desktop );
        flush();
    }
}

void KWinWaylandBackend::raise( WId w )
{
    if( kde3_window_v1* p = proxyOf( w )) {
        kde3_window_v1_raise( p );
        flush();
    }
}

void KWinWaylandBackend::lower( WId w )
{
    if( kde3_window_v1* p = proxyOf( w )) {
        kde3_window_v1_lower( p );
        flush();
    }
}

void KWinWaylandBackend::setCurrentDesktop( int desktop )
{
    if( desktop < 1 )
        return;
    kde3_wm_v1_set_current_desktop( wm, desktop );
    flush();
}

void KWinWaylandBackend::setOutputDesktop( int desktop, const QPoint& p )
{
    if( desktop < 1 )
        return;
    kde3_wm_v1_set_output_desktop( wm, desktop, p.x(), p.y());
    flush();
}

void KWinWaylandBackend::setDesktopName( int desktop, const QString& name )
{
    if( desktop < 1 )
        return;
    kde3_wm_v1_set_desktop_name( wm, desktop, name.utf8().data());
    flush();
}

void KWinWaylandBackend::setNumberOfDesktops( int n )
{
    if( n < 1 )
        return;
    kde3_wm_v1_set_number_of_desktops( wm, n );
    flush();
}

#include "kwinwayland_p.moc"

#endif
