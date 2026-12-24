/*
  The names of DCOP over D-Bus, for libDCOP, dcopserver and
  dcopserver_shutdown.  (Internal: no installed header.)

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
*/

#ifndef DCOPBUS_P_H
#define DCOPBUS_P_H

#include <qcstring.h>
#include <stdio.h>
#include <stdlib.h>

static const char DCOPInterface[] = "org.kde.DCOP";
static const char DCOPPath[] = "/org/kde/DCOP";
static const char DCOPFailed[] = "org.kde.DCOP.Error.Failed";
// the signal that ends the session's DCOP clients (once the end of the
// DCOP server, whose clients then exited)
static const char DCOPTerminate[] = "Terminate";

/*********************************************
 * Names on the bus
 *********************************************/

// Any bytes as a bus name element (path: an object path element, no '-')
static inline QCString escapeName( const QCString &s, bool path )
{
    QCString r;
    for ( uint i = 0; i < s.length(); ++i ) {
        uchar c = s[i];
        bool plain = ( c >= 'a' && c <= 'z' ) || ( c >= 'A' && c <= 'Z' )
                     || ( c >= '0' && c <= '9' && i > 0 ) || ( c == '-' && !path );
        if ( plain ) {
            r += char( c );
        } else {
            char b[4];
            snprintf( b, sizeof( b ), "_%02x", c );
            r += b;
        }
    }
    if ( r.isEmpty() )
        r = "_";
    return r;
}

static inline int hexValue( char c )
{
    if ( c >= '0' && c <= '9' ) return c - '0';
    if ( c >= 'a' && c <= 'f' ) return c - 'a' + 10;
    if ( c >= 'A' && c <= 'F' ) return c - 'A' + 10;
    return -1;
}

static inline QCString unescapeName( const char *s )
{
    QCString r;
    if ( !strcmp( s, "_" ) )
        return r;
    for ( const char *p = s; *p; ++p ) {
        if ( *p == '_' && hexValue( p[1] ) >= 0 && hexValue( p[2] ) >= 0 ) {
            r += char( hexValue( p[1] ) * 16 + hexValue( p[2] ) );
            p += 2;
        } else {
            r += *p;
        }
    }
    return r;
}

// The session's part of the names: the display the application runs on,
// or $DCOPSESSION (a session as dcop --list-sessions names it)
static inline QCString sessionElement()
{
    const char *chosen = ::getenv( "DCOPSESSION" );
    if ( chosen && *chosen )
        return escapeName( chosen, true );
    static QCString element;
    if ( element.isEmpty() ) {
        QCString disp = ::getenv( "WAYLAND_DISPLAY" );
        if ( disp.isEmpty() ) {
            disp = ::getenv( "DISPLAY" );
            int i = disp.findRev( '.' );
            if ( i >= 0 && i > disp.findRev( ':' ) )
                disp.truncate( i ); // the screen
        }
        if ( disp.isEmpty() )
            disp = "nodisplay";
        element = escapeName( disp, true );
    }
    return element;
}

static inline QCString busPrefix()
{
    return "org.kde.dcop." + sessionElement() + ".";
}

static inline QCString busNameOf( const QCString &app )
{
    return busPrefix() + escapeName( app, false );
}

static inline QCString signalPath()
{
    return QCString( DCOPPath ) + "/" + sessionElement();
}

// The name a client in daemon mode (DCOPClient::setDaemonMode) owns too:
// it does not keep a kdeinit --suicide session alive
static inline QCString daemonNameOf( const char *unique )
{
    return "org.kde.dcopdaemon." + sessionElement() + "." + escapeName( unique, true );
}

#endif
