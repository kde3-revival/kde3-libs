/*****************************************************************

dcopserver_shutdown: the end of the session's DCOP applications

DCOP runs over the session bus (see dcopclient.cpp), which outlives the
session; what the DCOP server did when it was told to shut down is done
here:

  - the signal terminateKDE() from "DCOPServer" (kded and klauncher quit),
  - up to 10 s for the session's DCOP applications to exit,
  - the end of those left: the signal Terminate, to each of them (they
    exit, as when the DCOP server went).

Only the applications there when it starts: a session that starts after it
is not touched.

  dcopserver_shutdown          returns at once, the rest in the background
  dcopserver_shutdown --wait   returns once the applications exited (or
                               a few seconds after Terminate)
  dcopserver_shutdown --nokill does nothing (the DCOP server's)

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.

******************************************************************/

#include <qcstring.h>
#include <qvaluelist.h>

#include <sys/time.h>
#include <sys/types.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <dbus/dbus.h>

#include "dcopbus_p.h"

static DBusMessage *busCall( DBusConnection *conn, const char *method, const char *arg )
{
    DBusMessage *m = dbus_message_new_method_call( DBUS_SERVICE_DBUS, DBUS_PATH_DBUS,
                                                   DBUS_INTERFACE_DBUS, method );
    if ( !m )
        return 0;
    if ( arg )
        dbus_message_append_args( m, DBUS_TYPE_STRING, &arg, DBUS_TYPE_INVALID );
    DBusMessage *r = dbus_connection_send_with_reply_and_block( conn, m, 25000, 0 );
    dbus_message_unref( m );
    if ( r && dbus_message_get_type( r ) != DBUS_MESSAGE_TYPE_METHOD_RETURN ) {
        dbus_message_unref( r );
        r = 0;
    }
    return r;
}

// The owners of the session's DCOP applications
static QValueList<QCString> owners( DBusConnection *conn )
{
    QValueList<QCString> result;
    QCString prefix = busPrefix();
    DBusMessage *r = busCall( conn, "ListNames", 0 );
    if ( !r )
        return result;
    DBusMessageIter it, sub;
    QValueList<QCString> names;
    if ( dbus_message_iter_init( r, &it ) && dbus_message_iter_get_arg_type( &it ) == DBUS_TYPE_ARRAY ) {
        dbus_message_iter_recurse( &it, &sub );
        while ( dbus_message_iter_get_arg_type( &sub ) == DBUS_TYPE_STRING ) {
            const char *name;
            dbus_message_iter_get_basic( &sub, &name );
            if ( strncmp( name, prefix.data(), prefix.length() ) == 0 )
                names.append( name );
            dbus_message_iter_next( &sub );
        }
    }
    dbus_message_unref( r );
    for ( QValueList<QCString>::ConstIterator n = names.begin(); n != names.end(); ++n ) {
        DBusMessage *o = busCall( conn, "GetNameOwner", *n );
        const char *owner = 0;
        if ( o && dbus_message_get_args( o, 0, DBUS_TYPE_STRING, &owner, DBUS_TYPE_INVALID )
             && !result.contains( owner ) )
            result.append( owner );
        if ( o )
            dbus_message_unref( o );
    }
    return result;
}

// Those of them still there
static QValueList<QCString> alive( DBusConnection *conn, const QValueList<QCString> &list )
{
    QValueList<QCString> result;
    for ( QValueList<QCString>::ConstIterator it = list.begin(); it != list.end(); ++it ) {
        DBusMessage *r = busCall( conn, "NameHasOwner", *it );
        dbus_bool_t has = FALSE;
        if ( r && dbus_message_get_args( r, 0, DBUS_TYPE_BOOLEAN, &has, DBUS_TYPE_INVALID ) && has )
            result.append( *it );
        if ( r )
            dbus_message_unref( r );
    }
    return result;
}

static long long nowMs()
{
    struct timeval tv;
    gettimeofday( &tv, 0 );
    return (long long) tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

static QValueList<QCString> waitFor( DBusConnection *conn, QValueList<QCString> list, int ms )
{
    long long end = nowMs() + ms;
    while ( !list.isEmpty() && nowMs() < end ) {
        usleep( 100000 );
        list = alive( conn, list );
    }
    return list;
}

static void appendBytes( DBusMessageIter *it, const char *s )
{
    DBusMessageIter sub;
    int len = strlen( s );
    dbus_message_iter_open_container( it, DBUS_TYPE_ARRAY, DBUS_TYPE_BYTE_AS_STRING, &sub );
    dbus_message_iter_append_fixed_array( &sub, DBUS_TYPE_BYTE, &s, len );
    dbus_message_iter_close_container( it, &sub );
}

static int shutdown( DBusConnection *conn, const QValueList<QCString> &apps, bool wait )
{
    // terminateKDE(), from "DCOPServer", to those connected to it
    DBusMessage *m = dbus_message_new_signal( signalPath().data(), DCOPInterface, "Signal" );
    if ( m ) {
        DBusMessageIter it;
        dbus_message_iter_init_append( m, &it );
        appendBytes( &it, "DCOPServer" );
        appendBytes( &it, "" );
        appendBytes( &it, "terminateKDE()" );
        appendBytes( &it, "" );
        dbus_connection_send( conn, m, 0 );
        dbus_message_unref( m );
        dbus_connection_flush( conn );
    }

    QValueList<QCString> left = waitFor( conn, apps, 10000 );

    // the end of the others
    for ( QValueList<QCString>::ConstIterator it = left.begin(); it != left.end(); ++it ) {
        DBusMessage *t = dbus_message_new_signal( signalPath().data(), DCOPInterface, DCOPTerminate );
        if ( !t )
            continue;
        dbus_message_set_destination( t, *it );
        dbus_connection_send( conn, t, 0 );
        dbus_message_unref( t );
    }
    dbus_connection_flush( conn );

    if ( wait )
        waitFor( conn, left, 5000 );
    return 0;
}

int main( int argc, char **argv )
{
    bool wait = false;
    for ( int i = 1; i < argc; ++i ) {
        if ( strcmp( argv[i], "--nokill" ) == 0 )
            return 0;
        if ( strcmp( argv[i], "--wait" ) == 0 )
            wait = true;
    }

    DBusError error;
    dbus_error_init( &error );
    DBusConnection *conn = dbus_bus_get_private( DBUS_BUS_SESSION, &error );
    if ( !conn ) {
        // no bus: no DCOP application
        dbus_error_free( &error );
        return 0;
    }
    dbus_connection_set_exit_on_disconnect( conn, FALSE );

    QValueList<QCString> apps = owners( conn );
    if ( apps.isEmpty() )
        return 0;

    if ( wait )
        return shutdown( conn, apps, true );

    // in the background (the connection is the child's only)
    pid_t pid = fork();
    if ( pid < 0 )
        return shutdown( conn, apps, false );
    if ( pid == 0 ) {
        setsid();
        signal( SIGHUP, SIG_IGN );
        _exit( shutdown( conn, apps, false ) );
    }
    return 0;
}
