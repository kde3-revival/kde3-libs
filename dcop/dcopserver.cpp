/*****************************************************************

What is left of the DCOP server

DCOP runs over the session bus (see dcopclient.cpp): there is no server.
kdeinit still starts "dcopserver", and aborts when it fails:

  dcopserver            checks that the session bus can be reached, exits
  dcopserver --suicide  (kdeinit --suicide: kdeinit started by an
                        application outside a KDE session) stays in the
                        background while the session's DCOP applications
                        run, the daemons not counted (setDaemonMode), as
                        the DCOP server did; 10 s after the last one it
                        ends the session's DCOP clients (they exited when
                        the DCOP server did) and exits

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

#include <config.h>

#include <qcstring.h>
#include <qstringlist.h>
#include <qvaluelist.h>

#include <sys/time.h>
#include <sys/types.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <dbus/dbus.h>

#include <kdemacros.h>

#include "dcopbus_p.h"

static QValueList<QCString> listNames( DBusConnection *conn, const QCString &prefix )
{
    QValueList<QCString> names;
    DBusMessage *m = dbus_message_new_method_call( DBUS_SERVICE_DBUS, DBUS_PATH_DBUS,
                                                   DBUS_INTERFACE_DBUS, "ListNames" );
    DBusMessage *r = m ? dbus_connection_send_with_reply_and_block( conn, m, 25000, 0 ) : 0;
    if ( m )
        dbus_message_unref( m );
    if ( !r )
        return names;
    DBusMessageIter it, sub;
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
    return names;
}

static QCString nameOwner( DBusConnection *conn, const char *name )
{
    QCString owner;
    DBusMessage *m = dbus_message_new_method_call( DBUS_SERVICE_DBUS, DBUS_PATH_DBUS,
                                                   DBUS_INTERFACE_DBUS, "GetNameOwner" );
    if ( !m )
        return owner;
    dbus_message_append_args( m, DBUS_TYPE_STRING, &name, DBUS_TYPE_INVALID );
    DBusMessage *r = dbus_connection_send_with_reply_and_block( conn, m, 25000, 0 );
    dbus_message_unref( m );
    if ( r ) {
        const char *o = 0;
        if ( dbus_message_get_type( r ) == DBUS_MESSAGE_TYPE_METHOD_RETURN
             && dbus_message_get_args( r, 0, DBUS_TYPE_STRING, &o, DBUS_TYPE_INVALID ) )
            owner = o;
        dbus_message_unref( r );
    }
    return owner;
}

// The session's DCOP applications, the daemons not counted
static int countApplications( DBusConnection *conn )
{
    QValueList<QCString> daemons;
    QCString daemonPrefix = "org.kde.dcopdaemon." + sessionElement() + ".";
    QValueList<QCString> names = listNames( conn, daemonPrefix );
    for ( QValueList<QCString>::ConstIterator it = names.begin(); it != names.end(); ++it )
        daemons.append( nameOwner( conn, *it ) );

    int n = 0;
    names = listNames( conn, busPrefix() );
    for ( QValueList<QCString>::ConstIterator it = names.begin(); it != names.end(); ++it ) {
        QCString owner = nameOwner( conn, *it );
        if ( !owner.isEmpty() && !daemons.contains( owner ) )
            ++n;
    }
    return n;
}

static long long nowMs()
{
    struct timeval tv;
    gettimeofday( &tv, 0 );
    return (long long) tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

static int watch( DBusConnection *conn, int readyFd )
{
    // one watcher for the session
    QCString self = "org.kde.dcopserver." + sessionElement();
    int r = dbus_bus_request_name( conn, self.data(), DBUS_NAME_FLAG_DO_NOT_QUEUE, 0 );
    if ( readyFd >= 0 ) {
        char c = 0;
        (void) ::write( readyFd, &c, 1 );
        ::close( readyFd );
    }
    if ( r != DBUS_REQUEST_NAME_REPLY_PRIMARY_OWNER )
        return 0; // another one watches

    for ( int i = 0; i < 2; ++i ) {
        QCString ns = i ? "org.kde.dcopdaemon." + sessionElement() : busPrefix();
        if ( !i )
            ns.truncate( ns.length() - 1 );
        QCString rule = "type='signal',sender='" DBUS_SERVICE_DBUS "',interface='" DBUS_INTERFACE_DBUS
                        "',member='NameOwnerChanged',arg0namespace='" + ns + "'";
        dbus_bus_add_match( conn, rule.data(), 0 );
    }

    const int grace = 10000; // as the DCOP server
    int count = countApplications( conn );
    long long idleSince = count ? 0 : nowMs();
    for ( ;; ) {
        int timeout = -1;
        if ( idleSince ) {
            timeout = int( idleSince + grace - nowMs() );
            if ( timeout <= 0 )
                break;
        }
        if ( !dbus_connection_read_write( conn, timeout ) )
            return 0; // the bus went: so did its clients
        bool changed = false;
        DBusMessage *m;
        while ( ( m = dbus_connection_pop_message( conn ) ) ) {
            if ( dbus_message_is_signal( m, DBUS_INTERFACE_DBUS, "NameOwnerChanged" ) )
                changed = true;
            else if ( dbus_message_is_signal( m, DBUS_INTERFACE_LOCAL, "Disconnected" ) ) {
                dbus_message_unref( m );
                return 0;
            }
            dbus_message_unref( m );
        }
        if ( changed ) {
            count = countApplications( conn );
            if ( count )
                idleSince = 0;
            else if ( !idleSince )
                idleSince = nowMs();
        }
    }

    // the end, as the DCOP server's
    dbus_bus_release_name( conn, self.data(), 0 );
    DBusMessage *t = dbus_message_new_signal( signalPath().data(), DCOPInterface, DCOPTerminate );
    if ( t ) {
        dbus_connection_send( conn, t, 0 );
        dbus_message_unref( t );
    }
    dbus_connection_flush( conn );
    return 0;
}

extern "C" KDE_EXPORT int kdemain( int argc, char *argv[] )
{
    bool suicide = false;
    bool nofork = false;
    for ( int i = 1; i < argc; ++i ) {
        if ( strcmp( argv[i], "--suicide" ) == 0 )
            suicide = true;
        else if ( strcmp( argv[i], "--nofork" ) == 0 )
            nofork = true;
        // (--nosid, --nolocal, --serverid: the DCOP server's)
    }

    DBusError error;
    dbus_error_init( &error );
    DBusConnection *conn = dbus_bus_get_private( DBUS_BUS_SESSION, &error );
    if ( !conn ) {
        fprintf( stderr, "dcopserver: DCOP needs the session bus: %s\n",
                 error.message ? error.message : "no connection" );
        dbus_error_free( &error );
        return 1;
    }
    dbus_connection_set_exit_on_disconnect( conn, FALSE );
    if ( !suicide ) {
        dbus_connection_close( conn );
        dbus_connection_unref( conn );
        return 0;
    }
    if ( nofork )
        return watch( conn, -1 );

    // in the background: kdeinit waits for this process
    int ready[2];
    if ( pipe( ready ) != 0 )
        return 1;
    // (the connection is not used by both processes: the parent only waits)
    pid_t pid = fork();
    if ( pid < 0 )
        return 1;
    if ( pid == 0 ) {
        ::close( ready[0] );
        setsid();
        signal( SIGHUP, SIG_IGN );
        int r = watch( conn, ready[1] );
        _exit( r );
    }
    ::close( ready[1] );
    char c;
    while ( ::read( ready[0], &c, 1 ) < 0 && errno == EINTR )
        ;
    return 0;
}
