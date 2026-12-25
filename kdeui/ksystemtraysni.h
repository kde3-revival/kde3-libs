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

#ifndef KSYSTEMTRAYSNI_H
#define KSYSTEMTRAYSNI_H

#include <qobject.h>
#include <qguardedptr.h>
#include <qcstring.h>
#include <qstring.h>
#include <qvaluelist.h>
#include <qvaluevector.h>
#include <qmap.h>

class KSystemTray;
class QPopupMenu;
class QTimer;
struct KSystemTraySNIRef;
struct _GDBusConnection;
struct _GDBusMethodInvocation;
struct _GVariant;

/*
  KSystemTray on Wayland, which has no system tray of embedded windows
  (XEmbed): the icon as a StatusNotifierItem on the session bus, which the
  trays of Wayland desktops show (kicker's among them), its menu as
  com.canonical.dbusmenu, which the tray shows as its own popup.

  The tray's clicks come back as the clicks of the icon: Activate is a left
  click, SecondaryActivate a middle one, Scroll a wheel event, so that every
  KSystemTray subclass does what it does on X11.  The menu is the one the
  icon would show on a right click: the click is made, the popup menu it
  shows is caught before it maps and given to the tray instead.

  An item has a bus connection of its own while the icon is shown: its
  unique name is the item; when the icon hides the connection closes and
  the tray drops the item.  Private to libkdeui.
*/
class KSystemTraySNI : public QObject
{
    Q_OBJECT
public:
    KSystemTraySNI( KSystemTray* tray );
    ~KSystemTraySNI();

    bool eventFilter( QObject* o, QEvent* e );

    // from the D-Bus callbacks
    void itemMethod( const char* method, _GVariant* parameters, _GDBusMethodInvocation* invocation );
    _GVariant* itemProperty( const char* name );
    void menuMethod( const char* method, _GVariant* parameters, _GDBusMethodInvocation* invocation );
    _GVariant* menuProperty( const char* name );
    void registerItem();
    // the watcher took the item (a tray shows it)
    bool isDocked() const { return docked; }
    void setDocked( bool d ) { docked = d; }

private slots:
    void poll();
    void doClick();
    void doMenuEvent();
    void hideCaptured();

private:
    struct Node
    {
        Node() : id( 0 ), qtId( -1 ) {}
        int id;
        QGuardedPtr<QPopupMenu> menu;       // the menu the item is in (0: the root)
        int qtId;                           // its id in that menu
        QGuardedPtr<QPopupMenu> submenu;    // the root's menu, or the item's submenu
        QValueList<int> children;           // indexes in nodes
    };

    void connectBus();
    void disconnectBus();
    void updateIcon( bool emitSignals );
    void emitSignal( const char* name );
    void sendClick( int button );
    void captureMenu();
    void buildNodes();
    void addChildren( int index, QPopupMenu* menu, int depth );
    int stableId( QPopupMenu* menu, int qtId );
    _GVariant* nodeLayout( int index, int depth );
    _GVariant* nodeProperties( const Node& n );
    int findNode( int id ) const;

    QGuardedPtr<KSystemTray> tray;
    _GDBusConnection* connection;
    KSystemTraySNIRef* ref;
    unsigned int itemObject, menuObject, watcherWatch;
    QTimer* pollTimer;
    bool updateScheduled;
    bool docked;
    // what the properties give
    QByteArray iconData;        // ARGB32, network order
    int iconWidth, iconHeight;
    QString toolTip, title;
    // what the tray asked for, done from the event loop
    int pendingButton, pendingDelta;
    bool pendingHorizontal;
    int lastX, lastY;
    // the menu caught from a right click, its tree for dbusmenu
    bool capturing;
    QGuardedPtr<QPopupMenu> captured;
    QValueVector<Node> nodes;
    QMap<QString, int> ids;
    int nextId;
    unsigned int revision;
    QValueList<int> pendingEvents;
};

#endif
