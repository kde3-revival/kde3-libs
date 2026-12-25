/* This file is part of the KDE libraries
   Copyright (C) 2026 Serghei Amelian

   This library is free software; you can redistribute it and/or
   modify it under the terms of the GNU Library General Public
   License version 2 as published by the Free Software Foundation.

   This library is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
   Library General Public License for more details.

   You should have received a copy of the GNU Library General Public License
   along with this library; see the file COPYING.LIB.  If not, write to
   the Free Software Foundation, Inc., 51 Franklin Street, Fifth Floor,
   Boston, MA 02110-1301, USA.
*/

// GIO first: Qt defines "signals", which GLib uses as an identifier.
#include <gio/gio.h>
#include <string.h>

#include <qapplication.h>
#include <qbuffer.h>
#include <qimage.h>
#include <qpixmap.h>
#include <qpopupmenu.h>
#include <qtimer.h>
#include <qtooltip.h>

#include <kapplication.h>
#include <kconfig.h>
#include <kdebug.h>
#include <kglobal.h>
#include <kinstance.h>

#include "ksystemtray.h"
#include "ksystemtraysni.h"

// Qt's Wayland back end: the window is not shown (the menus caught)
extern void qt_wl_set_window_tray( WId ) __attribute__((weak));

static const char ItemPath[] = "/StatusNotifierItem";
static const char ItemInterface[] = "org.kde.StatusNotifierItem";
static const char MenuPath[] = "/MenuBar";
static const char MenuInterface[] = "com.canonical.dbusmenu";
static const char WatcherName[] = "org.kde.StatusNotifierWatcher";

static const int PollInterval = 2000;  // ms: icons that change unseen (no paint event)
static const int MaxIconSide = 256;
static const int MaxMenuDepth = 8;
static const int MaxMenuNodes = 1000;

static const char ItemXml[] =
    "<node>"
    " <interface name='org.kde.StatusNotifierItem'>"
    "  <method name='Activate'><arg type='i' direction='in'/><arg type='i' direction='in'/></method>"
    "  <method name='SecondaryActivate'><arg type='i' direction='in'/><arg type='i' direction='in'/></method>"
    "  <method name='ContextMenu'><arg type='i' direction='in'/><arg type='i' direction='in'/></method>"
    "  <method name='Scroll'><arg type='i' direction='in'/><arg type='s' direction='in'/></method>"
    "  <method name='ProvideXdgActivationToken'><arg type='s' direction='in'/></method>"
    "  <property name='Category' type='s' access='read'/>"
    "  <property name='Id' type='s' access='read'/>"
    "  <property name='Title' type='s' access='read'/>"
    "  <property name='Status' type='s' access='read'/>"
    "  <property name='WindowId' type='i' access='read'/>"
    "  <property name='IconName' type='s' access='read'/>"
    "  <property name='IconPixmap' type='a(iiay)' access='read'/>"
    "  <property name='OverlayIconName' type='s' access='read'/>"
    "  <property name='OverlayIconPixmap' type='a(iiay)' access='read'/>"
    "  <property name='AttentionIconName' type='s' access='read'/>"
    "  <property name='AttentionIconPixmap' type='a(iiay)' access='read'/>"
    "  <property name='AttentionMovieName' type='s' access='read'/>"
    "  <property name='ToolTip' type='(sa(iiay)ss)' access='read'/>"
    "  <property name='ItemIsMenu' type='b' access='read'/>"
    "  <property name='Menu' type='o' access='read'/>"
    "  <signal name='NewTitle'/>"
    "  <signal name='NewIcon'/>"
    "  <signal name='NewAttentionIcon'/>"
    "  <signal name='NewOverlayIcon'/>"
    "  <signal name='NewToolTip'/>"
    "  <signal name='NewStatus'><arg type='s'/></signal>"
    " </interface>"
    "</node>";

static const char MenuXml[] =
    "<node>"
    " <interface name='com.canonical.dbusmenu'>"
    "  <method name='GetLayout'>"
    "   <arg type='i' direction='in'/><arg type='i' direction='in'/><arg type='as' direction='in'/>"
    "   <arg type='u' direction='out'/><arg type='(ia{sv}av)' direction='out'/>"
    "  </method>"
    "  <method name='GetGroupProperties'>"
    "   <arg type='ai' direction='in'/><arg type='as' direction='in'/>"
    "   <arg type='a(ia{sv})' direction='out'/>"
    "  </method>"
    "  <method name='GetProperty'>"
    "   <arg type='i' direction='in'/><arg type='s' direction='in'/><arg type='v' direction='out'/>"
    "  </method>"
    "  <method name='Event'>"
    "   <arg type='i' direction='in'/><arg type='s' direction='in'/>"
    "   <arg type='v' direction='in'/><arg type='u' direction='in'/>"
    "  </method>"
    "  <method name='EventGroup'>"
    "   <arg type='a(isvu)' direction='in'/><arg type='ai' direction='out'/>"
    "  </method>"
    "  <method name='AboutToShow'><arg type='i' direction='in'/><arg type='b' direction='out'/></method>"
    "  <method name='AboutToShowGroup'>"
    "   <arg type='ai' direction='in'/><arg type='ai' direction='out'/><arg type='ai' direction='out'/>"
    "  </method>"
    "  <property name='Version' type='u' access='read'/>"
    "  <property name='TextDirection' type='s' access='read'/>"
    "  <property name='Status' type='s' access='read'/>"
    "  <property name='IconThemePath' type='as' access='read'/>"
    "  <signal name='ItemsPropertiesUpdated'><arg type='a(ia{sv})'/><arg type='a(ias)'/></signal>"
    "  <signal name='LayoutUpdated'><arg type='u'/><arg type='i'/></signal>"
    "  <signal name='ItemActivationRequested'><arg type='i'/><arg type='u'/></signal>"
    " </interface>"
    "</node>";

/*
  What the D-Bus callbacks get: the item, while it is on the bus.  GDBus may
  still call a registration's function for a call already in the queue
  after the item left the bus; each registration holds a reference.
*/
struct KSystemTraySNIRef
{
    KSystemTraySNI* sni;
    int refs;
};

static gpointer refTake( KSystemTraySNIRef* r )
{
    r->refs++;
    return r;
}

static void refDrop( gpointer p )
{
    KSystemTraySNIRef* r = static_cast<KSystemTraySNIRef*>( p );
    if( --r->refs == 0 )
        delete r;
}

static GDBusNodeInfo* nodeInfo( const char* xml )
{
    GError* error = 0;
    GDBusNodeInfo* info = g_dbus_node_info_new_for_xml( xml, &error );
    if( !info )
    {
        kdWarning() << "KSystemTray: " << error->message << endl;
        g_error_free( error );
    }
    return info;
}

static GDBusNodeInfo* itemInfo()
{
    static GDBusNodeInfo* info = nodeInfo( ItemXml );
    return info;
}

static GDBusNodeInfo* menuInfo()
{
    static GDBusNodeInfo* info = nodeInfo( MenuXml );
    return info;
}

static void itemCall( GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar* method,
                      GVariant* parameters, GDBusMethodInvocation* invocation, gpointer data )
{
    KSystemTraySNI* sni = static_cast<KSystemTraySNIRef*>( data )->sni;
    if( !sni )
        g_dbus_method_invocation_return_dbus_error( invocation, "org.freedesktop.DBus.Error.UnknownObject", "Gone" );
    else
        sni->itemMethod( method, parameters, invocation );
}

static GVariant* itemGet( GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar* property,
                          GError** error, gpointer data )
{
    KSystemTraySNI* sni = static_cast<KSystemTraySNIRef*>( data )->sni;
    GVariant* value = sni ? sni->itemProperty( property ) : 0;
    if( !value )
        g_set_error( error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_PROPERTY, "No property %s", property );
    return value;
}

static void menuCall( GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar* method,
                      GVariant* parameters, GDBusMethodInvocation* invocation, gpointer data )
{
    KSystemTraySNI* sni = static_cast<KSystemTraySNIRef*>( data )->sni;
    if( !sni )
        g_dbus_method_invocation_return_dbus_error( invocation, "org.freedesktop.DBus.Error.UnknownObject", "Gone" );
    else
        sni->menuMethod( method, parameters, invocation );
}

static GVariant* menuGet( GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar* property,
                          GError** error, gpointer data )
{
    KSystemTraySNI* sni = static_cast<KSystemTraySNIRef*>( data )->sni;
    GVariant* value = sni ? sni->menuProperty( property ) : 0;
    if( !value )
        g_set_error( error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_PROPERTY, "No property %s", property );
    return value;
}

static const GDBusInterfaceVTable itemVTable = { itemCall, itemGet, 0, { 0 } };
static const GDBusInterfaceVTable menuVTable = { menuCall, menuGet, 0, { 0 } };

static void watcherAppeared( GDBusConnection*, const gchar*, const gchar*, gpointer data )
{
    KSystemTraySNI* sni = static_cast<KSystemTraySNIRef*>( data )->sni;
    if( sni )
        sni->registerItem();
}

static void watcherVanished( GDBusConnection*, const gchar*, gpointer data )
{
    KSystemTraySNI* sni = static_cast<KSystemTraySNIRef*>( data )->sni;
    if( sni )
        sni->setDocked( false );
}

static void registered( GObject* source, GAsyncResult* result, gpointer data )
{
    GError* error = 0;
    GVariant* reply = g_dbus_connection_call_finish( G_DBUS_CONNECTION( source ), result, &error );
    KSystemTraySNI* sni = static_cast<KSystemTraySNIRef*>( data )->sni;
    if( sni )
        sni->setDocked( reply != 0 );
    refDrop( data );
    if( reply )
        g_variant_unref( reply );
    else
    {
        if( !g_error_matches( error, G_IO_ERROR, G_IO_ERROR_CANCELLED )
            && !g_error_matches( error, G_IO_ERROR, G_IO_ERROR_CLOSED ) )
            kdWarning() << "KSystemTray: the StatusNotifierWatcher refused the icon: " << error->message << endl;
        g_error_free( error );
    }
}

// Qt's "&File\tCtrl+F" as dbusmenu's "_File"
static QString menuLabel( const QString& text )
{
    QString t = text;
    int tab = t.find( '\t' );
    if( tab >= 0 )
        t.truncate( tab );
    QString label;
    for( uint i = 0; i < t.length(); ++i )
    {
        QChar c = t[ i ];
        if( c == '&' )
        {
            if( i + 1 < t.length() && t[ i + 1 ] == '&' )
            {
                label += '&';
                ++i;
            }
            else
                label += '_';
        }
        else if( c == '_' )
            label += "__";
        else
            label += c;
    }
    return label;
}

static void addString( GVariantBuilder* b, const char* key, const QString& value )
{
    g_variant_builder_add( b, "{sv}", key, g_variant_new_string( value.utf8().data() ) );
}

// QPopupMenu emits aboutToShow() when it shows, which a submenu never does
// here; the menus that fill a submenu then need it.
class KSystemTraySNIMenu : public QPopupMenu
{
public:
    void emitAboutToShow() { emit aboutToShow(); }
};

KSystemTraySNI::KSystemTraySNI( KSystemTray* t )
    : QObject( t, "KSystemTraySNI" ), tray( t ), connection( 0 ), ref( 0 ),
      itemObject( 0 ), menuObject( 0 ), watcherWatch( 0 ), updateScheduled( false ), docked( false ),
      iconWidth( 0 ), iconHeight( 0 ), pendingButton( 0 ), pendingDelta( 0 ),
      pendingHorizontal( false ), lastX( 0 ), lastY( 0 ), capturing( false ),
      nextId( 1 ), revision( 1 )
{
    pollTimer = new QTimer( this );
    connect( pollTimer, SIGNAL( timeout() ), SLOT( poll() ) );

    // the size the tray would give it (KSystemTray::loadIcon()'s)
    KConfig* config = kapp->config();
    KConfigGroupSaver saver( config, "System Tray" );
    int side = config->readNumEntry( "systrayIconWidth", 22 );
    tray->resize( side, side );

    tray->installEventFilter( this );
    if( tray->isVisible() )
        connectBus();
}

KSystemTraySNI::~KSystemTraySNI()
{
    disconnectBus();
}

void KSystemTraySNI::connectBus()
{
    if( connection || !tray || !itemInfo() || !menuInfo() )
        return;
    GError* error = 0;
    gchar* address = g_dbus_address_get_for_bus_sync( G_BUS_TYPE_SESSION, 0, &error );
    if( address )
    {
        connection = g_dbus_connection_new_for_address_sync( address,
            GDBusConnectionFlags( G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT
                                  | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION ),
            0, 0, &error );
        g_free( address );
    }
    if( !connection )
    {
        kdWarning() << "KSystemTray: no session bus, the icon is not shown: " << error->message << endl;
        g_error_free( error );
        return;
    }
    g_dbus_connection_set_exit_on_close( connection, FALSE );

    ref = new KSystemTraySNIRef;
    ref->sni = this;
    ref->refs = 1;
    itemObject = g_dbus_connection_register_object( connection, ItemPath, itemInfo()->interfaces[ 0 ],
                                                    &itemVTable, refTake( ref ), refDrop, 0 );
    menuObject = g_dbus_connection_register_object( connection, MenuPath, menuInfo()->interfaces[ 0 ],
                                                    &menuVTable, refTake( ref ), refDrop, 0 );
    updateIcon( false );
    // (the watcher may come later, or come again: kicker restarted)
    watcherWatch = g_bus_watch_name_on_connection( connection, WatcherName, G_BUS_NAME_WATCHER_FLAGS_NONE,
                                                   watcherAppeared, watcherVanished, refTake( ref ), refDrop );
    pollTimer->start( PollInterval );
}

void KSystemTraySNI::disconnectBus()
{
    if( !connection )
        return;
    pollTimer->stop();
    docked = false;
    g_bus_unwatch_name( watcherWatch );
    if( itemObject )
        g_dbus_connection_unregister_object( connection, itemObject );
    if( menuObject )
        g_dbus_connection_unregister_object( connection, menuObject );
    watcherWatch = itemObject = menuObject = 0;
    ref->sni = 0;
    refDrop( ref );
    ref = 0;
    // the name goes with the connection: the trays drop the item
    g_dbus_connection_close( connection, 0, 0, 0 );
    g_object_unref( connection );
    connection = 0;
}

void KSystemTraySNI::registerItem()
{
    if( !connection )
        return;
    g_dbus_connection_call( connection, WatcherName, "/StatusNotifierWatcher", WatcherName,
                            "RegisterStatusNotifierItem",
                            g_variant_new( "(s)", g_dbus_connection_get_unique_name( connection ) ),
                            0, G_DBUS_CALL_FLAGS_NONE, -1, 0, registered, refTake( ref ) );
}

void KSystemTraySNI::emitSignal( const char* name )
{
    if( connection )
        g_dbus_connection_emit_signal( connection, 0, ItemPath, ItemInterface, name, 0, 0 );
}

bool KSystemTraySNI::eventFilter( QObject* o, QEvent* e )
{
    if( o == tray )
    {
        switch( e->type() )
        {
        case QEvent::Show:
            connectBus();
            break;
        case QEvent::Hide:
            disconnectBus();
            break;
        case QEvent::Paint:
            // painted: the icon may have changed
            if( connection && !updateScheduled )
            {
                updateScheduled = true;
                QTimer::singleShot( 0, this, SLOT( poll() ) );
            }
            break;
        default:
            break;
        }
        return false;
    }
    // A menu of the icon, shown by the click made: not on the screen (there
    // is no window for it to pop up from), given to the tray.
    if( capturing && e->type() == QEvent::Show && o->isWidgetType() && o->inherits( "QPopupMenu" ) )
    {
        QPopupMenu* menu = static_cast<QPopupMenu*>( o );
        if( !captured )
            captured = menu;
        if( &qt_wl_set_window_tray != NULL )
            qt_wl_set_window_tray( menu->winId() );
        // (a menu exec()'d ends its event loop then)
        QTimer::singleShot( 0, this, SLOT( hideCaptured() ) );
    }
    return false;
}

void KSystemTraySNI::poll()
{
    updateScheduled = false;
    updateIcon( true );
}

void KSystemTraySNI::updateIcon( bool emitSignals )
{
    if( !tray )
        return;

    // the pixmap as it is, with its transparency; or what the icon paints
    QPixmap pixmap;
    if( tray->pixmap() && !tray->pixmap()->isNull() )
        pixmap = *tray->pixmap();
    else if( tray->width() > 0 && tray->height() > 0 )
        pixmap = QPixmap::grabWidget( tray );
    QImage image = pixmap.convertToImage();
    if( image.width() > MaxIconSide || image.height() > MaxIconSide )
        image = image.smoothScale( MaxIconSide, MaxIconSide, QImage::ScaleMin );
    if( !image.isNull() )
        image = image.convertDepth( 32 );
    QByteArray data( image.width() * image.height() * 4 );
    uchar* out = reinterpret_cast<uchar*>( data.data() );
    for( int y = 0; y < image.height(); ++y )
    {
        const QRgb* line = reinterpret_cast<const QRgb*>( image.scanLine( y ) );
        for( int x = 0; x < image.width(); ++x )
        {
            QRgb c = line[ x ];
            *out++ = image.hasAlphaBuffer() ? qAlpha( c ) : 255;
            *out++ = qRed( c );
            *out++ = qGreen( c );
            *out++ = qBlue( c );
        }
    }
    if( data.size() != iconData.size() || memcmp( data.data(), iconData.data(), data.size() ) != 0
        || image.width() != iconWidth )
    {
        iconData = data;
        iconWidth = image.width();
        iconHeight = image.height();
        if( emitSignals )
            emitSignal( "NewIcon" );
    }

    QString newTitle = tray->caption();
    if( newTitle != title )
    {
        title = newTitle;
        if( emitSignals )
        {
            emitSignal( "NewTitle" );
            emitSignal( "NewToolTip" );
        }
    }
    QString tip = QToolTip::textFor( tray );
    if( tip == title )
        tip = QString::null;
    if( tip != toolTip )
    {
        toolTip = tip;
        if( emitSignals )
            emitSignal( "NewToolTip" );
    }
}

static GVariant* pixmapVariant( const QByteArray& data, int width, int height )
{
    GVariantBuilder b;
    g_variant_builder_init( &b, G_VARIANT_TYPE( "a(iiay)" ) );
    if( width > 0 && height > 0 )
        g_variant_builder_add( &b, "(ii@ay)", width, height,
                               g_variant_new_fixed_array( G_VARIANT_TYPE_BYTE, data.data(), data.size(), 1 ) );
    return g_variant_builder_end( &b );
}

GVariant* KSystemTraySNI::itemProperty( const char* name )
{
    if( !strcmp( name, "Category" ) )
        return g_variant_new_string( "ApplicationStatus" );
    if( !strcmp( name, "Id" ) )
        return g_variant_new_string( KGlobal::instance()->instanceName().data() );
    if( !strcmp( name, "Title" ) )
        return g_variant_new_string( title.utf8().data() );
    if( !strcmp( name, "Status" ) )
        return g_variant_new_string( "Active" );
    if( !strcmp( name, "WindowId" ) )
        return g_variant_new_int32( 0 );
    if( !strcmp( name, "IconName" ) || !strcmp( name, "OverlayIconName" )
        || !strcmp( name, "AttentionIconName" ) || !strcmp( name, "AttentionMovieName" ) )
        return g_variant_new_string( "" );
    if( !strcmp( name, "IconPixmap" ) )
        return pixmapVariant( iconData, iconWidth, iconHeight );
    if( !strcmp( name, "OverlayIconPixmap" ) || !strcmp( name, "AttentionIconPixmap" ) )
        return pixmapVariant( QByteArray(), 0, 0 );
    if( !strcmp( name, "ToolTip" ) )
        return g_variant_new( "(s@a(iiay)ss)", "", pixmapVariant( QByteArray(), 0, 0 ),
                              title.utf8().data(), toolTip.utf8().data() );
    if( !strcmp( name, "ItemIsMenu" ) )
        return g_variant_new_boolean( FALSE );
    if( !strcmp( name, "Menu" ) )
        return g_variant_new_object_path( MenuPath );
    return 0;
}

void KSystemTraySNI::itemMethod( const char* method, GVariant* parameters, GDBusMethodInvocation* invocation )
{
    // The clicks are made from the event loop: what they do may wait
    // (dialogs), the reply does not.
    if( !strcmp( method, "Activate" ) || !strcmp( method, "SecondaryActivate" ) )
    {
        g_variant_get( parameters, "(ii)", &lastX, &lastY );
        pendingButton = method[ 0 ] == 'A' ? Qt::LeftButton : Qt::MidButton;
        QTimer::singleShot( 0, this, SLOT( doClick() ) );
    }
    else if( !strcmp( method, "Scroll" ) )
    {
        gint32 delta = 0;
        const char* orientation = "";
        g_variant_get( parameters, "(i&s)", &delta, &orientation );
        bool horizontal = !g_ascii_strcasecmp( orientation, "horizontal" );
        if( pendingDelta && horizontal != pendingHorizontal )
            pendingDelta = 0;
        pendingDelta += delta;
        pendingHorizontal = horizontal;
        QTimer::singleShot( 0, this, SLOT( doClick() ) );
    }
    else if( !strcmp( method, "ContextMenu" ) )
    {
        // the menu is the dbusmenu one: no window to pop up a menu from
        g_variant_get( parameters, "(ii)", &lastX, &lastY );
    }
    // ProvideXdgActivationToken: nothing to do with it
    g_dbus_method_invocation_return_value( invocation, 0 );
}

void KSystemTraySNI::sendClick( int button )
{
    QPoint local = tray->rect().center();
    QPoint global( lastX, lastY );
    QMouseEvent press( QEvent::MouseButtonPress, local, global, button, Qt::NoButton );
    QApplication::sendEvent( tray, &press );
    if( tray && button == Qt::RightButton && !captured )
    {
        QContextMenuEvent menuEvent( QContextMenuEvent::Mouse, local, global, Qt::NoButton );
        QApplication::sendEvent( tray, &menuEvent );
    }
    if( tray )
    {
        QMouseEvent release( QEvent::MouseButtonRelease, local, global, button, button );
        QApplication::sendEvent( tray, &release );
    }
}

void KSystemTraySNI::doClick()
{
    if( !tray || capturing )
        return;
    int button = pendingButton;
    int delta = pendingDelta;
    pendingButton = pendingDelta = 0;

    // a menu the click shows is not shown (KSystemTray's on the middle button)
    capturing = true;
    captured = 0;
    qApp->installEventFilter( this );
    if( button )
        sendClick( button );
    if( delta && tray )
    {
        QWheelEvent wheel( tray->rect().center(), QPoint( lastX, lastY ), delta, Qt::NoButton,
                           pendingHorizontal ? Qt::Horizontal : Qt::Vertical );
        QApplication::sendEvent( tray, &wheel );
    }
    qApp->removeEventFilter( this );
    capturing = false;
    hideCaptured();
    captured = 0;
}

void KSystemTraySNI::hideCaptured()
{
    if( captured && captured->isVisible() )
        captured->hide();
}

void KSystemTraySNI::captureMenu()
{
    if( !tray || capturing )
        return;
    capturing = true;
    captured = 0;
    qApp->installEventFilter( this );
    sendClick( Qt::RightButton );
    qApp->removeEventFilter( this );
    capturing = false;
    hideCaptured();
    buildNodes();
}

int KSystemTraySNI::stableId( QPopupMenu* menu, int qtId )
{
    // the same item keeps its id while the menu lives: a tray asks for a
    // submenu by the id it had
    if( ids.count() > 4 * MaxMenuNodes )
        ids.clear();
    QString key = QString( "%1:%2" ).arg( (unsigned long)menu ).arg( qtId );
    QMap<QString, int>::ConstIterator it = ids.find( key );
    if( it != ids.end() )
        return *it;
    int id = nextId++;
    if( nextId <= 0 )
        nextId = 1;
    ids.insert( key, id );
    return id;
}

void KSystemTraySNI::buildNodes()
{
    nodes.clear();
    ++revision;
    Node root;
    root.submenu = captured;
    nodes.append( root );
    addChildren( 0, captured, 0 );
}

void KSystemTraySNI::addChildren( int index, QPopupMenu* menu, int depth )
{
    if( !menu || depth > MaxMenuDepth )
        return;
    if( depth > 0 )
        static_cast<KSystemTraySNIMenu*>( menu )->emitAboutToShow();
    for( uint i = 0; i < menu->count() && int( nodes.count() ) < MaxMenuNodes; ++i )
    {
        int qtId = menu->idAt( i );
        QMenuItem* item = menu->findItem( qtId );
        // (titles and other widgets: not for a tray's menu)
        if( !item || item->widget() || ( item->custom() && item->text().isEmpty() ) )
            continue;
        Node node;
        node.id = stableId( menu, qtId );
        node.menu = menu;
        node.qtId = qtId;
        node.submenu = item->popup();
        int child = nodes.count();
        nodes.append( node );
        nodes[ index ].children.append( child );
        if( item->popup() )
            addChildren( child, item->popup(), depth + 1 );
    }
}

int KSystemTraySNI::findNode( int id ) const
{
    for( uint i = 0; i < nodes.count(); ++i )
        if( nodes[ i ].id == id )
            return i;
    return -1;
}

GVariant* KSystemTraySNI::nodeProperties( const Node& n )
{
    GVariantBuilder b;
    g_variant_builder_init( &b, G_VARIANT_TYPE( "a{sv}" ) );
    if( n.id == 0 )
    {
        addString( &b, "children-display", "submenu" );
        return g_variant_builder_end( &b );
    }
    QPopupMenu* menu = n.menu;
    QMenuItem* item = menu ? menu->findItem( n.qtId ) : 0;
    if( !item )
    {
        g_variant_builder_add( &b, "{sv}", "visible", g_variant_new_boolean( FALSE ) );
        return g_variant_builder_end( &b );
    }
    if( item->isSeparator() )
    {
        addString( &b, "type", "separator" );
        return g_variant_builder_end( &b );
    }
    addString( &b, "label", menuLabel( menu->text( n.qtId ) ) );
    bool enabled = menu->isItemEnabled( n.qtId );
    if( !enabled )
        g_variant_builder_add( &b, "{sv}", "enabled", g_variant_new_boolean( FALSE ) );
    if( !menu->isItemVisible( n.qtId ) )
        g_variant_builder_add( &b, "{sv}", "visible", g_variant_new_boolean( FALSE ) );
    QIconSet* icons = menu->iconSet( n.qtId );
    if( icons && !icons->isNull() )
    {
        QPixmap pixmap = icons->pixmap( QIconSet::Small, enabled ? QIconSet::Normal : QIconSet::Disabled );
        QByteArray png;
        QBuffer buffer( png );
        if( buffer.open( IO_WriteOnly ) && pixmap.save( &buffer, "PNG" ) )
        {
            buffer.close();
            g_variant_builder_add( &b, "{sv}", "icon-data",
                                   g_variant_new_fixed_array( G_VARIANT_TYPE_BYTE, png.data(), png.size(), 1 ) );
        }
    }
    bool checked = menu->isItemChecked( n.qtId );
    if( checked || menu->isCheckable() )
    {
        addString( &b, "toggle-type", "checkmark" );
        g_variant_builder_add( &b, "{sv}", "toggle-state", g_variant_new_int32( checked ? 1 : 0 ) );
    }
    if( n.submenu )
        addString( &b, "children-display", "submenu" );
    return g_variant_builder_end( &b );
}

GVariant* KSystemTraySNI::nodeLayout( int index, int depth )
{
    const Node& n = nodes[ index ];
    GVariantBuilder children;
    g_variant_builder_init( &children, G_VARIANT_TYPE( "av" ) );
    if( depth != 0 )
        for( QValueList<int>::ConstIterator it = n.children.begin(); it != n.children.end(); ++it )
            g_variant_builder_add( &children, "v", nodeLayout( *it, depth < 0 ? -1 : depth - 1 ) );
    return g_variant_new( "(i@a{sv}av)", n.id, nodeProperties( n ), &children );
}

GVariant* KSystemTraySNI::menuProperty( const char* name )
{
    if( !strcmp( name, "Version" ) )
        return g_variant_new_uint32( 3 );
    if( !strcmp( name, "TextDirection" ) )
        return g_variant_new_string( QApplication::reverseLayout() ? "rtl" : "ltr" );
    if( !strcmp( name, "Status" ) )
        return g_variant_new_string( "normal" );
    if( !strcmp( name, "IconThemePath" ) )
        return g_variant_new_strv( 0, 0 );
    return 0;
}

void KSystemTraySNI::menuMethod( const char* method, GVariant* parameters, GDBusMethodInvocation* invocation )
{
    if( !strcmp( method, "AboutToShow" ) )
    {
        gint32 id = 0;
        g_variant_get( parameters, "(i)", &id );
        // the menu of a right click, now: what it shows may have changed
        if( id == 0 )
            captureMenu();
        g_dbus_method_invocation_return_value( invocation, g_variant_new( "(b)", id == 0 ) );
    }
    else if( !strcmp( method, "AboutToShowGroup" ) )
    {
        g_dbus_method_invocation_return_value( invocation, g_variant_new( "(@ai@ai)",
            g_variant_new_array( G_VARIANT_TYPE_INT32, 0, 0 ), g_variant_new_array( G_VARIANT_TYPE_INT32, 0, 0 ) ) );
    }
    else if( !strcmp( method, "GetLayout" ) )
    {
        gint32 parent = 0, depth = -1;
        g_variant_get( parameters, "(ii@as)", &parent, &depth, (GVariant**)0 );
        // (a tray that asks without AboutToShow)
        if( parent == 0 && !captured )
            captureMenu();
        int index = findNode( parent );
        if( index < 0 )
        {
            g_dbus_method_invocation_return_dbus_error( invocation, "org.freedesktop.DBus.Error.InvalidArgs",
                                                        "No such menu item" );
            return;
        }
        g_dbus_method_invocation_return_value( invocation,
            g_variant_new( "(u@(ia{sv}av))", revision, nodeLayout( index, depth ) ) );
    }
    else if( !strcmp( method, "GetGroupProperties" ) )
    {
        GVariantIter* idsIter = 0;
        g_variant_get( parameters, "(ai@as)", &idsIter, (GVariant**)0 );
        GVariantBuilder b;
        g_variant_builder_init( &b, G_VARIANT_TYPE( "a(ia{sv})" ) );
        gint32 id;
        while( g_variant_iter_next( idsIter, "i", &id ) )
        {
            int index = findNode( id );
            if( index >= 0 )
                g_variant_builder_add( &b, "(i@a{sv})", id, nodeProperties( nodes[ index ] ) );
        }
        g_variant_iter_free( idsIter );
        g_dbus_method_invocation_return_value( invocation, g_variant_new( "(@a(ia{sv}))", g_variant_builder_end( &b ) ) );
    }
    else if( !strcmp( method, "GetProperty" ) )
    {
        gint32 id = 0;
        const char* name = "";
        g_variant_get( parameters, "(i&s)", &id, &name );
        int index = findNode( id );
        GVariant* value = 0;
        if( index >= 0 )
        {
            GVariant* properties = nodeProperties( nodes[ index ] );
            g_variant_ref_sink( properties );
            value = g_variant_lookup_value( properties, name, 0 );
            g_variant_unref( properties );
        }
        if( value )
            g_dbus_method_invocation_return_value( invocation, g_variant_new( "(v)", value ) );
        else
            g_dbus_method_invocation_return_dbus_error( invocation, "org.freedesktop.DBus.Error.InvalidArgs",
                                                        "No such property" );
        if( value )
            g_variant_unref( value );
    }
    else if( !strcmp( method, "Event" ) || !strcmp( method, "EventGroup" ) )
    {
        GVariantIter* events = 0;
        GVariant* single = 0;
        if( method[ 5 ] == 0 )
        {
            single = g_variant_new_array( G_VARIANT_TYPE( "(isvu)" ), &parameters, 1 );
            g_variant_ref_sink( single );
            events = g_variant_iter_new( single );
        }
        else
            g_variant_get( parameters, "(a(isvu))", &events );
        gint32 id;
        const char* event;
        GVariant* data;
        guint32 time;
        while( g_variant_iter_next( events, "(i&svu)", &id, &event, &data, &time ) )
        {
            if( !strcmp( event, "clicked" ) && findNode( id ) > 0 )
                pendingEvents.append( id );
            g_variant_unref( data );
        }
        g_variant_iter_free( events );
        if( single )
            g_variant_unref( single );
        if( !pendingEvents.isEmpty() )
            QTimer::singleShot( 0, this, SLOT( doMenuEvent() ) );
        if( method[ 5 ] == 0 )
            g_dbus_method_invocation_return_value( invocation, 0 );
        else
            g_dbus_method_invocation_return_value( invocation,
                g_variant_new( "(@ai)", g_variant_new_array( G_VARIANT_TYPE_INT32, 0, 0 ) ) );
    }
    else
        g_dbus_method_invocation_return_dbus_error( invocation, "org.freedesktop.DBus.Error.UnknownMethod",
                                                    "Unknown method" );
}

void KSystemTraySNI::doMenuEvent()
{
    QValueList<int> events = pendingEvents;
    pendingEvents.clear();
    for( QValueList<int>::ConstIterator it = events.begin(); it != events.end(); ++it )
    {
        int index = findNode( *it );
        if( index <= 0 )
            continue;
        Node n = nodes[ index ];
        if( !n.menu || n.submenu || !n.menu->isItemEnabled( n.qtId ) )
            continue;
        int at = n.menu->indexOf( n.qtId );
        if( at >= 0 )
            n.menu->activateItemAt( at );
    }
}

#include "ksystemtraysni.moc"
