/*****************************************************************

Copyright (c) 1999 Preston Brown <pbrown@kde.org>
Copyright (c) 1999 Matthias Ettrich <ettrich@kde.org>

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
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL THE
AUTHORS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN
AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

******************************************************************/

// qt <-> dcop integration
#include <qobjectlist.h>
#include <qmetaobject.h>
#include <qvariant.h>
#include <qtimer.h>
#include <qintdict.h>
#include <qeventloop.h>
// end of qt <-> dcop integration

#include "config.h"

#include <config.h>
#include <dcopref.h>

#include <sys/time.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <fcntl.h>
#include <unistd.h>

#include <ctype.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <assert.h>
#include <string.h>

#ifndef QT_CLEAN_NAMESPACE
#define QT_CLEAN_NAMESPACE
#endif
#include <qguardedptr.h>
#include <qtextstream.h>
#include <qfile.h>
#include <qdir.h>
#include <qapplication.h>
#include <qsocketnotifier.h>
#include <qregexp.h>

#include <private/qucomextra_p.h>

#include <dcopglobal.h>
#include <dcopclient.h>
#include <dcopobject.h>

#include <dbus/dbus.h>

/*
  DCOP over D-Bus

  Each DCOPClient is a connection to the session bus.  An application id is
  the bus name org.kde.dcop.<session>.<appId> (escaped), <session> the
  display the application runs on (WAYLAND_DISPLAY, else DISPLAY, else
  "nodisplay"), so that two sessions of a user keep their applications
  apart, as the DCOP servers of two displays did.  What the DCOP server did
  every client does itself over the bus: registerAs is RequestName (a name
  taken gets -2, -3, ...), registeredApplications ListNames, the
  notifications NameOwnerChanged, a DCOP signal a bus signal that each
  client delivers to its own connections.  Calls to the pseudo application
  "DCOPServer" are answered so, locally.

  A call is the method Call (Send, Find) of org.kde.DCOP at /org/kde/DCOP:
  (ay fromApp, ay toApp, ay objId, ay fun, ay data, u key), its reply
  (ay replyType, ay replyData), its failure the error
  org.kde.DCOP.Error.Failed.  The strings are bytes, as DCOP's QCStrings.
  A delayed reply (a transaction) is the reply sent later.  The key keeps
  DCOP's nested calls: while a call waits for its reply, the calls of the
  same chain (the key the call was made with) are processed, others wait.

  The connection is libdbus's, read and written here: no thread, no
  dispatching (kdeinit forks without exec; a call processes the calls that
  come while it waits, which libdbus's dispatching cannot do recursively).
*/

// #define DCOPCLIENT_DEBUG	1

extern QMap<QCString, DCOPObject *> * kde_dcopObjMap; // defined in dcopobject.cpp

/*********************************************
 * Keep track of local clients
 *********************************************/
typedef QAsciiDict<DCOPClient> client_map_t;
static client_map_t *DCOPClient_CliMap = 0;

static
client_map_t *cliMap()
{
    if (!DCOPClient_CliMap)
        DCOPClient_CliMap = new client_map_t;
    return DCOPClient_CliMap;
}

DCOPClient *DCOPClient::findLocalClient( const QCString &_appId )
{
    return cliMap()->find(_appId.data());
}

static
void registerLocalClient( const QCString &_appId, DCOPClient *client )
{
    cliMap()->replace(_appId.data(), client);
}

static
void unregisterLocalClient( const QCString &_appId )
{
    client_map_t *map = cliMap();
    map->remove(_appId.data());
}
/////////////////////////////////////////////////////////

template class QPtrList<DCOPObjectProxy>;
template class QPtrList<DCOPClientTransaction>;

// A message that waits: a call, a send or a signal's slot, while a call of
// another chain waits for its reply.
struct DCOPClientMessage
{
    int opcode;
    Q_UINT32 key;
    QCString fromApp, app, objId, fun;
    QByteArray data;
    DBusMessage *msg; // the call to answer (0: a send, a signal)
};

// A connection of a DCOP signal to one of this client's objects (the DCOP
// server kept them).
struct DCOPSignalConnection
{
    QCString sender, senderObj, signal, recvObj, slot;
    QCString senderOwner; // volatile: the sender's unique bus name
};

class DCOPClient::ReplyStruct
{
public:
    enum ReplyStatus { Pending, Ok, Failed };
    ReplyStruct() {
        status = Pending;
        replyType = 0;
        replyData = 0;
        replyId = -1;
        transactionId = -1;
        replyObject = 0;
        serial = 0;
    }
    ReplyStatus status;
    QCString* replyType;
    QByteArray* replyData;
    int replyId;
    Q_INT32 transactionId; // -1 while the reply is awaited, then 0
    QCString calledApp;
    QGuardedPtr<QObject> replyObject;
    QCString replySlot;
    dbus_uint32_t serial; // of the call
};

class DCOPClientPrivate
{
public:
    DCOPClient *parent;
    QCString appId;
    DBusConnection *conn;
    QCString uniqueName;
    QCString busName; // ours, while registered

    static const char* serverAddr; // a bus address instead of the session bus's
    QSocketNotifier *notifier;
    bool non_blocking_call_lock;
    bool registered;
    bool foreign_server;
    bool accept_calls;
    bool accept_calls_override; // If true, user has specified policy.
    bool qt_bridge_enabled;

    QCString senderId;
    QCString objId;
    QCString function;

    QCString defaultObject;
    QPtrList<DCOPClientTransaction> *transactionList;
    bool transaction;
    Q_INT32 transactionId;
    int opcode;
    DBusMessage *currentMsg; // the call being processed

    // Special key values:
    // 0 : Not specified
    // 1 : DCOPSend
    // 2 : Priority
    // >= 42: Normal
    Q_UINT32 key;
    Q_UINT32 currentKey;
    Q_UINT32 currentKeySaved;

    QTimer postMessageTimer;
    QPtrList<DCOPClientMessage> messages;

    // the calls that await their replies, synchronous and asynchronous
    QPtrList<DCOPClient::ReplyStruct> pendingReplies;
    QPtrList<DCOPClient::ReplyStruct> asyncReplyQueue;

    struct LocalTransactionResult
    {
        QCString replyType;
        QByteArray replyData;
    };

    QIntDict<LocalTransactionResult> localTransActionList;

    QTimer eventLoopTimer;
    QTimer drainTimer;

    // what the DCOP server did
    int notifications; // setNotifications(true) counted
    bool terminated; // the session ended (dcopserver_shutdown)
    bool ownerMatch, signalMatch;
    QPtrList<DCOPSignalConnection> signalConnections;

    DBusMessage *newCall( int opcode, const QCString &remApp, const QCString &remObj,
                          const QCString &fun, const QByteArray &data, Q_UINT32 key );
    bool sendMessage( DBusMessage *m, dbus_uint32_t *serial = 0 );
    void reply( DBusMessage *call, bool ok, const QCString &replyType, const QByteArray &replyData );
    void processQueue( DCOPClient::ReplyStruct *waiting );
    void handleMessage( DBusMessage *m );
    void handleReply( DBusMessage *m );
    void handleSignal( DBusMessage *m );
    void processIncoming( int opcode, Q_UINT32 key, const QCString &fromApp, const QCString &app,
                          const QCString &objId, const QCString &fun, const QByteArray &data,
                          DBusMessage *msg, bool canPost );
    void scheduleDrain();
    // the DCOP server's functions
    bool serverReceive( const QCString &obj, const QCString &fun, const QByteArray &data,
                        QCString &replyType, QByteArray &replyData );
    QCString requestName( const QCString &app );
    QCStringList applications();
    QCString nameOwner( const QCString &app );
    void emitSignal( const QCString &fromApp, const QCString &obj, const QCString &signal,
                     const QByteArray &data );
    bool connectSignal( const QCString &sender, const QCString &senderObj, const QCString &signal,
                        const QCString &receiverObj, const QCString &slot, bool Volatile );
    bool disconnectSignal( const QCString &sender, const QCString &senderObj, const QCString &signal,
                           const QCString &receiverObj, const QCString &slot );
    void updateMatches();
};

class DCOPClientTransaction
{
public:
    Q_INT32 id;
    Q_UINT32 key;
    QCString senderId;
    DBusMessage *msg; // the call to answer
};

#include "dcopbus_p.h"

// The key of the calls a client begins: from its unique name, unique on the bus
static Q_UINT32 keyOf( const QCString &unique )
{
    int dot = unique.find( '.' );
    Q_UINT32 major = unique.mid( 1, dot - 1 ).toUInt();
    Q_UINT32 minor = unique.mid( dot + 1 ).toUInt();
    return 42 + ( ( major * 1000003u + minor ) & 0x3fffffff );
}

static void appendBytes( DBusMessageIter *it, const char *data, int len )
{
    DBusMessageIter sub;
    dbus_message_iter_open_container( it, DBUS_TYPE_ARRAY, DBUS_TYPE_BYTE_AS_STRING, &sub );
    dbus_message_iter_append_fixed_array( &sub, DBUS_TYPE_BYTE, &data, len );
    dbus_message_iter_close_container( it, &sub );
}

static void appendBytes( DBusMessageIter *it, const QCString &s )
{
    appendBytes( it, s.data() ? s.data() : "", s.length() );
}

static void appendBytes( DBusMessageIter *it, const QByteArray &a )
{
    appendBytes( it, a.data() ? a.data() : "", a.size() );
}

static bool readBytes( DBusMessageIter *it, QByteArray &out )
{
    if ( dbus_message_iter_get_arg_type( it ) != DBUS_TYPE_ARRAY
         || dbus_message_iter_get_element_type( it ) != DBUS_TYPE_BYTE )
        return false;
    DBusMessageIter sub;
    dbus_message_iter_recurse( it, &sub );
    const char *p = 0;
    int n = 0;
    dbus_message_iter_get_fixed_array( &sub, &p, &n );
    out.duplicate( p, n );
    dbus_message_iter_next( it );
    return true;
}

static bool readBytes( DBusMessageIter *it, QCString &out )
{
    QByteArray a;
    if ( !readBytes( it, a ) )
        return false;
    out.resize( a.size() + 1 );
    if ( a.size() )
        memcpy( out.data(), a.data(), a.size() );
    out[ (int)a.size() ] = '\0';
    return true;
}

QCString DCOPClient::iceauthPath()
{
#ifdef Q_OS_WIN32
	char	szPath[512];
	char *	pszFilePart;
	int		ret;
	ret = SearchPathA(NULL,"iceauth.exe",NULL,sizeof(szPath)/sizeof(szPath[0]),szPath,&pszFilePart);
	if(ret != 0)
		return QCString(szPath);
#else
    QCString path = ::getenv("PATH");
    if (path.isEmpty())
        path = "/bin:/usr/bin";
    path += ":/usr/bin/X11:/usr/X11/bin:/usr/X11R6/bin";
    QCString fPath = strtok(path.data(), ":\b");
    while (!fPath.isNull())
    {
        fPath += "/iceauth";
        if (access(fPath.data(), X_OK) == 0)
        {
            return fPath;
        }
   
        fPath = strtok(NULL, ":\b");
    }
#endif
    return 0;
}

QCString DCOPClient::iceauthFile()
{
    // The ICE authority file, by the rules of the system libICE:
    // $ICEAUTHORITY, else $XDG_RUNTIME_DIR/ICEauthority, else
    // $HOME/.ICEauthority.  Pass it to iceauth with -f, never rely on
    // iceauth's own default.  (DCOP itself does not use ICE any more; the
    // session manager does.)
    QCString file = ::getenv( "ICEAUTHORITY" );
    if ( !file.isEmpty() )
        return file;
    QCString dir = ::getenv( "XDG_RUNTIME_DIR" );
    if ( !dir.isEmpty() )
        return dir + "/ICEauthority";
    return QFile::encodeName( QDir::homeDirPath() ) + "/.ICEauthority";
}

static QCString dcopServerFile(const QCString &hostname, bool old)
{
    QCString fName = ::getenv("DCOPAUTHORITY");
    if (!old && !fName.isEmpty())
        return fName;

    fName = QFile::encodeName( QDir::homeDirPath() );
//    fName = ::getenv("HOME");
    if (fName.isEmpty())
    {
        fprintf(stderr, "Aborting. $HOME is not set.\n");
        exit(1);
    }
#ifdef Q_WS_X11
    QCString disp = getenv("DISPLAY");
#elif defined(Q_WS_QWS)
    QCString disp = getenv("QWS_DISPLAY");
#else
    QCString disp;
#endif
    if (disp.isEmpty())
        disp = "NODISPLAY";

    int i;
    if((i = disp.findRev('.')) > disp.findRev(KPATH_SEPARATOR) && i >= 0)
        disp.truncate(i);

    if (!old)
    {
        while( (i = disp.find(KPATH_SEPARATOR)) >= 0)
            disp[i] = '_';
    }

    fName += "/.DCOPserver_";
    if (hostname.isEmpty())
    {
        char hostName[256];
        hostName[0] = '\0';
        if (gethostname(hostName, sizeof(hostName)))
        {
            fName += "localhost";
        }
        else 
        {
            hostName[sizeof(hostName)-1] = '\0';
            fName += hostName;
        }
    }
    else
    {
        fName += hostname;
    }
    fName += "_"+disp;
    return fName;
}


// static
QCString DCOPClient::dcopServerFile(const QCString &hostname)
{
    return ::dcopServerFile(hostname, false);
}


// static
QCString DCOPClient::dcopServerFileOld(const QCString &hostname)
{
    return ::dcopServerFile(hostname, true);
}


const char* DCOPClientPrivate::serverAddr = 0;

/*********************************************
 * The connection: messages in and out
 *********************************************/

void DCOPClient::handleAsyncReply(ReplyStruct *replyStruct)
{
    if (replyStruct->replyObject)
    {
        QObject::connect(this, SIGNAL(callBack(int, const QCString&, const QByteArray &)),
               replyStruct->replyObject, replyStruct->replySlot);
        emit callBack(replyStruct->replyId, *(replyStruct->replyType), *(replyStruct->replyData));
        QObject::disconnect(this, SIGNAL(callBack(int, const QCString&, const QByteArray &)),
               replyStruct->replyObject, replyStruct->replySlot);
    }
    delete replyStruct->replyType;
    delete replyStruct->replyData;
    delete replyStruct;
}

DBusMessage *DCOPClientPrivate::newCall( int opcode, const QCString &remApp, const QCString &remObj,
                                         const QCString &fun, const QByteArray &data, Q_UINT32 k )
{
    QCString dest = busNameOf( remApp );
    if ( dest.length() > 255 )
        return 0;
    const char *member = opcode == DCOPSend ? "Send" : opcode == DCOPFind ? "Find" : "Call";
    DBusMessage *m = dbus_message_new_method_call( dest.data(), DCOPPath, DCOPInterface, member );
    if ( !m )
        return 0;
    DBusMessageIter it;
    dbus_message_iter_init_append( m, &it );
    appendBytes( &it, appId );
    appendBytes( &it, remApp );
    appendBytes( &it, remObj );
    appendBytes( &it, fun );
    appendBytes( &it, data );
    dbus_uint32_t uk = k;
    dbus_message_iter_append_basic( &it, DBUS_TYPE_UINT32, &uk );
    if ( opcode == DCOPSend )
        dbus_message_set_no_reply( m, TRUE );
    dbus_message_set_auto_start( m, FALSE );
    return m;
}

bool DCOPClientPrivate::sendMessage( DBusMessage *m, dbus_uint32_t *serial )
{
    if ( !conn )
        return false;
    bool ok = dbus_connection_send( conn, m, serial );
    // written now: nothing here writes later (no watches)
    dbus_connection_flush( conn );
    return ok;
}

void DCOPClientPrivate::reply( DBusMessage *call, bool ok, const QCString &replyType,
                               const QByteArray &replyData )
{
    if ( !call || !conn || dbus_message_get_no_reply( call ) )
        return;
    DBusMessage *r;
    if ( ok ) {
        r = dbus_message_new_method_return( call );
        if ( !r )
            return;
        DBusMessageIter it;
        dbus_message_iter_init_append( r, &it );
        appendBytes( &it, replyType );
        appendBytes( &it, replyData );
    } else {
        r = dbus_message_new_error( call, DCOPFailed, "The DCOP call failed" );
        if ( !r )
            return;
    }
    sendMessage( r );
    dbus_message_unref( r );
}

// The messages already read: up to the reply awaited, or all of them
void DCOPClientPrivate::processQueue( DCOPClient::ReplyStruct *waiting )
{
    DBusMessage *m;
    while ( conn && ( m = dbus_connection_pop_message( conn ) ) ) {
        handleMessage( m );
        dbus_message_unref( m );
        if ( waiting && waiting->transactionId != -1 )
            break;
    }
    if ( waiting )
        scheduleDrain(); // the rest later, from the event loop
}

void DCOPClientPrivate::scheduleDrain()
{
    if ( conn && dbus_connection_get_dispatch_status( conn ) == DBUS_DISPATCH_DATA_REMAINS )
        drainTimer.start( 0, true );
}

void DCOPClient::drainQueue()
{
    if ( d->notifier && !d->notifier->isEnabled() )
        return; // suspended: resume() drains
    if ( d->non_blocking_call_lock ) {
        // a call waits in a nested event loop: it reads
        if ( qApp )
            qApp->exit_loop();
        return;
    }
    d->processQueue( 0 );
}

void DCOPClientPrivate::handleReply( DBusMessage *m )
{
    dbus_uint32_t serial = dbus_message_get_reply_serial( m );
    DCOPClient::ReplyStruct *rs;
    for ( rs = pendingReplies.first(); rs; rs = pendingReplies.next() )
        if ( rs->serial == serial )
            break;
    if ( !rs )
        return; // a reply too late (the call timed out)
    pendingReplies.removeRef( rs );

    bool ok = false;
    if ( dbus_message_get_type( m ) == DBUS_MESSAGE_TYPE_METHOD_RETURN ) {
        DBusMessageIter it;
        if ( dbus_message_iter_init( m, &it ) )
            ok = readBytes( &it, *rs->replyType ) && readBytes( &it, *rs->replyData );
    }
    rs->status = ok ? DCOPClient::ReplyStruct::Ok : DCOPClient::ReplyStruct::Failed;
    rs->transactionId = 0;
    if ( !rs->replySlot.isEmpty() ) {
        // asynchronous: its slot; a failure has none (DCOP's callAsync
        // returned 0 for it)
        if ( ok )
            parent->handleAsyncReply( rs );
        else {
            delete rs->replyType;
            delete rs->replyData;
            delete rs;
        }
    }
}

static const char IntrospectXml[] =
    DBUS_INTROSPECT_1_0_XML_DOCTYPE_DECL_NODE
    "<node>\n"
    " <interface name='org.kde.DCOP'>\n"
    "  <method name='Call'><arg type='ay' direction='in'/><arg type='ay' direction='in'/>"
    "<arg type='ay' direction='in'/><arg type='ay' direction='in'/><arg type='ay' direction='in'/>"
    "<arg type='u' direction='in'/><arg type='ay' direction='out'/><arg type='ay' direction='out'/></method>\n"
    "  <method name='Find'><arg type='ay' direction='in'/><arg type='ay' direction='in'/>"
    "<arg type='ay' direction='in'/><arg type='ay' direction='in'/><arg type='ay' direction='in'/>"
    "<arg type='u' direction='in'/><arg type='ay' direction='out'/><arg type='ay' direction='out'/></method>\n"
    "  <method name='Send'><arg type='ay' direction='in'/><arg type='ay' direction='in'/>"
    "<arg type='ay' direction='in'/><arg type='ay' direction='in'/><arg type='ay' direction='in'/>"
    "<arg type='u' direction='in'/></method>\n"
    " </interface>\n"
    "</node>\n";

void DCOPClientPrivate::handleMessage( DBusMessage *m )
{
    switch ( dbus_message_get_type( m ) ) {
    case DBUS_MESSAGE_TYPE_METHOD_RETURN:
    case DBUS_MESSAGE_TYPE_ERROR:
        handleReply( m );
        return;
    case DBUS_MESSAGE_TYPE_SIGNAL:
        handleSignal( m );
        return;
    case DBUS_MESSAGE_TYPE_METHOD_CALL:
        break;
    default:
        return;
    }

    if ( dbus_message_is_method_call( m, DCOPInterface, "Call" )
         || dbus_message_is_method_call( m, DCOPInterface, "Find" )
         || dbus_message_is_method_call( m, DCOPInterface, "Send" ) ) {
        const char *member = dbus_message_get_member( m );
        int opcode = member[0] == 'S' ? DCOPSend : member[0] == 'F' ? DCOPFind : DCOPCall;
        QCString fromApp, app, objId, fun;
        QByteArray data;
        dbus_uint32_t k = 0;
        DBusMessageIter it;
        bool ok = dbus_message_iter_init( m, &it )
                  && readBytes( &it, fromApp ) && readBytes( &it, app ) && readBytes( &it, objId )
                  && readBytes( &it, fun ) && readBytes( &it, data )
                  && dbus_message_iter_get_arg_type( &it ) == DBUS_TYPE_UINT32;
        if ( !ok ) {
            reply( m, false, 0, QByteArray() );
            return;
        }
        dbus_message_iter_get_basic( &it, &k );
        processIncoming( opcode, k, fromApp, app, objId, fun, data, opcode == DCOPSend ? 0 : m, true );
        return;
    }

    DBusMessage *r = 0;
    if ( dbus_message_is_method_call( m, DBUS_INTERFACE_PEER, "Ping" ) ) {
        r = dbus_message_new_method_return( m );
    } else if ( dbus_message_is_method_call( m, DBUS_INTERFACE_PEER, "GetMachineId" ) ) {
        char *id = dbus_get_local_machine_id();
        r = dbus_message_new_method_return( m );
        if ( r && id )
            dbus_message_append_args( r, DBUS_TYPE_STRING, &id, DBUS_TYPE_INVALID );
        dbus_free( id );
    } else if ( dbus_message_is_method_call( m, DBUS_INTERFACE_INTROSPECTABLE, "Introspect" ) ) {
        const char *xml = IntrospectXml;
        r = dbus_message_new_method_return( m );
        if ( r )
            dbus_message_append_args( r, DBUS_TYPE_STRING, &xml, DBUS_TYPE_INVALID );
    } else if ( !dbus_message_get_no_reply( m ) ) {
        r = dbus_message_new_error( m, DBUS_ERROR_UNKNOWN_METHOD, "Not a DCOP method" );
    }
    if ( r ) {
        sendMessage( r );
        dbus_message_unref( r );
    }
}

void DCOPClientPrivate::handleSignal( DBusMessage *m )
{
    if ( dbus_message_is_signal( m, DBUS_INTERFACE_LOCAL, "Disconnected" ) ) {
        qWarning( "DCOP: lost the connection to the session bus" );
        QTimer::singleShot( 0, parent, SLOT( detachLost() ) );
        return;
    }
    if ( dbus_message_is_signal( m, DCOPInterface, DCOPTerminate )
         && dbus_message_has_path( m, signalPath().data() ) ) {
        // the end of the session: as the end of the DCOP server was
        QTimer::singleShot( 0, parent, SLOT( detachLost() ) );
        terminated = true;
        return;
    }

    if ( dbus_message_is_signal( m, DBUS_INTERFACE_DBUS, "NameOwnerChanged" ) ) {
        const char *name = 0, *oldOwner = 0, *newOwner = 0;
        if ( !dbus_message_get_args( m, 0, DBUS_TYPE_STRING, &name, DBUS_TYPE_STRING, &oldOwner,
                                     DBUS_TYPE_STRING, &newOwner, DBUS_TYPE_INVALID ) )
            return;
        QCString prefix = busPrefix();
        if ( strncmp( name, prefix.data(), prefix.length() ) != 0 )
            return;
        QCString app = unescapeName( name + prefix.length() );
        if ( !*newOwner ) {
            // volatile connections go with their sender
            DCOPSignalConnection *c = signalConnections.first();
            while ( c ) {
                if ( !c->senderOwner.isEmpty() && c->senderOwner == oldOwner ) {
                    signalConnections.remove();
                    c = signalConnections.current();
                } else {
                    c = signalConnections.next();
                }
            }
        }
        if ( !notifications )
            return;
        // as the DCOP server told them: a send from "DCOPServer", not to
        // the application itself
        QByteArray data;
        QDataStream ds( data, IO_WriteOnly );
        ds << app;
        if ( *newOwner && !*oldOwner && uniqueName != newOwner )
            processIncoming( DCOPSend, 1, "DCOPServer", appId, "", "applicationRegistered(QCString)",
                             data, 0, true );
        else if ( !*newOwner && *oldOwner && uniqueName != oldOwner )
            processIncoming( DCOPSend, 1, "DCOPServer", appId, "", "applicationRemoved(QCString)",
                             data, 0, true );
        return;
    }

    if ( dbus_message_is_signal( m, DCOPInterface, "Signal" )
         && dbus_message_has_path( m, signalPath().data() ) ) {
        QCString fromApp, senderObj, signal;
        QByteArray data;
        DBusMessageIter it;
        if ( !dbus_message_iter_init( m, &it ) || !readBytes( &it, fromApp )
             || !readBytes( &it, senderObj ) || !readBytes( &it, signal ) || !readBytes( &it, data ) )
            return;
        const char *sender = dbus_message_get_sender( m );
        // DCOPSignals::emitSignal: to each connection of this client
        QPtrList<DCOPSignalConnection> targets;
        for ( DCOPSignalConnection *c = signalConnections.first(); c; c = signalConnections.next() ) {
            if ( c->signal != signal )
                continue;
            bool doSend;
            if ( !c->senderOwner.isEmpty() )
                doSend = sender && c->senderOwner == sender;
            else if ( !c->sender.isEmpty() )
                doSend = c->sender == fromApp || c->sender == "DCOPServer";
            else
                doSend = true;
            if ( !c->senderObj.isEmpty() && c->senderObj != senderObj )
                doSend = false;
            if ( doSend )
                targets.append( c );
        }
        // (a slot may change the connections)
        QValueList<QCString> objs, slotNames;
        for ( DCOPSignalConnection *c = targets.first(); c; c = targets.next() ) {
            objs.append( c->recvObj );
            slotNames.append( c->slot );
        }
        QValueList<QCString>::ConstIterator o = objs.begin(), s = slotNames.begin();
        for ( ; o != objs.end(); ++o, ++s )
            processIncoming( DCOPSend, 1, fromApp, appId, *o, *s, data, 0, true );
    }
}

void DCOPClient::processPostedMessagesInternal()
{
    if ( d->messages.isEmpty() )
        return;
    QPtrListIterator<DCOPClientMessage> it (d->messages );
    DCOPClientMessage* msg ;
    while ( ( msg = it.current() ) ) {
        ++it;
        if ( d->currentKey && msg->key != d->currentKey )
            continue;
        d->messages.removeRef( msg );
        d->processIncoming( msg->opcode, msg->key, msg->fromApp, msg->app, msg->objId, msg->fun,
                            msg->data, msg->msg, false );
        if ( msg->msg )
            dbus_message_unref( msg->msg );
        delete msg;
    }
    if ( !d->messages.isEmpty() )
        d->postMessageTimer.start( 100, true );
}

/**
   Processes DCOPCall, DCOPFind and DCOPSend
 */
void DCOPClientPrivate::processIncoming( int op, Q_UINT32 k, const QCString &fromApp, const QCString &app,
                                         const QCString &obj, const QCString &fun, const QByteArray &data,
                                         DBusMessage *msg, bool canPost )
{
    if ( !accept_calls && ( op == DCOPSend ) )
        return;
    if ( fromApp.isEmpty() || !accept_calls ) {
        // (an empty sender is reserved for local calls) Call rejected.
        reply( msg, false, 0, QByteArray() );
        return;
    }

    senderId = fromApp;
    objId = obj;
    function = fun;

    if ( canPost && currentKey && k != currentKey ) {
        DCOPClientMessage* m = new DCOPClientMessage;
        m->opcode = op;
        m->key = k;
        m->fromApp = fromApp;
        m->app = app;
        m->objId = obj;
        m->fun = fun;
        m->data = data.copy();
        m->msg = msg ? dbus_message_ref( msg ) : 0;
        messages.append( m );
        postMessageTimer.start( 0, true );
        return;
    }

    QCString replyType;
    QByteArray replyData;
    bool b;
    Q_UINT32 oldCurrentKey = currentKey;
    if ( op != DCOPSend ) // DCOPSend doesn't change the current key
        currentKey = k;
    DBusMessage *oldMsg = currentMsg;
    currentMsg = msg;
    opcode = op;

    QGuardedPtr<DCOPClient> c = parent;
    if ( op == DCOPFind )
        b = parent->find( app, obj, fun, data, replyType, replyData );
    else
        b = parent->receive( app, obj, fun, data, replyType, replyData );
    if ( !c )
        return; // the client went

    currentMsg = oldMsg;
    if ( op == DCOPSend )
        return;

    if ( ( currentKey == k ) || ( oldCurrentKey != 2 ) )
        currentKey = oldCurrentKey;

    // Call delayed: endTransaction() replies.
    if ( parent->transactionId() )
        return;

    reply( msg, b, replyType, replyData );
}

/*********************************************
 * What the DCOP server did
 *********************************************/

// A call to the bus, waited for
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
    return r;
}

QCString DCOPClientPrivate::requestName( const QCString &app )
{
    if ( !busName.isEmpty() ) {
        dbus_bus_release_name( conn, busName.data(), 0 );
        busName = 0;
    }
    QCString id = app;
    for ( int n = 1; n < 10000; ) {
        QCString name = busNameOf( id );
        if ( name.length() > 255 )
            return QCString();
        int r = dbus_bus_request_name( conn, name.data(), DBUS_NAME_FLAG_DO_NOT_QUEUE, 0 );
        if ( r == DBUS_REQUEST_NAME_REPLY_PRIMARY_OWNER || r == DBUS_REQUEST_NAME_REPLY_ALREADY_OWNER ) {
            busName = name;
            return id;
        }
        if ( r != DBUS_REQUEST_NAME_REPLY_EXISTS )
            return QCString(); // the connection went
        // we already have this application, unify
        ++n;
        id = app + "-" + QCString().setNum( n );
    }
    return QCString();
}

QCStringList DCOPClientPrivate::applications()
{
    QCStringList result;
    DBusMessage *r = busCall( conn, "ListNames", 0 );
    if ( !r )
        return result;
    QCString prefix = busPrefix();
    DBusMessageIter it, sub;
    if ( dbus_message_iter_init( r, &it ) && dbus_message_iter_get_arg_type( &it ) == DBUS_TYPE_ARRAY ) {
        dbus_message_iter_recurse( &it, &sub );
        while ( dbus_message_iter_get_arg_type( &sub ) == DBUS_TYPE_STRING ) {
            const char *name;
            dbus_message_iter_get_basic( &sub, &name );
            if ( strncmp( name, prefix.data(), prefix.length() ) == 0 )
                result.append( unescapeName( name + prefix.length() ) );
            dbus_message_iter_next( &sub );
        }
    }
    dbus_message_unref( r );
    return result;
}

QCString DCOPClientPrivate::nameOwner( const QCString &app )
{
    QCString name = busNameOf( app );
    if ( app.isEmpty() || name.length() > 255 )
        return QCString();
    QCString owner;
    DBusMessage *r = busCall( conn, "GetNameOwner", name.data() );
    if ( r ) {
        const char *o = 0;
        if ( dbus_message_get_type( r ) == DBUS_MESSAGE_TYPE_METHOD_RETURN
             && dbus_message_get_args( r, 0, DBUS_TYPE_STRING, &o, DBUS_TYPE_INVALID ) )
            owner = o;
        dbus_message_unref( r );
    }
    return owner;
}

void DCOPClientPrivate::emitSignal( const QCString &fromApp, const QCString &obj, const QCString &signal,
                                    const QByteArray &data )
{
    DBusMessage *m = dbus_message_new_signal( signalPath().data(), DCOPInterface, "Signal" );
    if ( !m )
        return;
    DBusMessageIter it;
    dbus_message_iter_init_append( m, &it );
    appendBytes( &it, fromApp );
    appendBytes( &it, obj );
    appendBytes( &it, signal );
    appendBytes( &it, data );
    sendMessage( m );
    dbus_message_unref( m );
}

bool DCOPClientPrivate::connectSignal( const QCString &sender, const QCString &senderObj,
                                       const QCString &signal, const QCString &receiverObj,
                                       const QCString &slot, bool Volatile )
{
    // the slot takes the signal's arguments, or their beginning
    QCString signalArgs, slotArgs;
    int i, j;
    i = signal.find( '(' );
    if ( i < 0 ) return false;
    signalArgs = signal.mid( i + 1 );
    j = signalArgs.find( ')' );
    if ( j < 0 ) return false;
    signalArgs.truncate( j );
    i = slot.find( '(' );
    if ( i < 0 ) return false;
    slotArgs = slot.mid( i + 1 );
    j = slotArgs.find( ')' );
    if ( j < 0 ) return false;
    slotArgs.truncate( j );

    if ( signalArgs != slotArgs ) {
        // Maybe the signal has more arguments than the slot...
        if ( signalArgs.length() <= slotArgs.length() )
            return false;
        if ( ( slotArgs.length() > 0 ) && ( signalArgs[slotArgs.length()] != ',' ) )
            return false;
        if ( signalArgs.left( slotArgs.length() ) != slotArgs )
            return false;
    }

    QCString owner;
    if ( Volatile ) {
        owner = nameOwner( sender );
        if ( owner.isEmpty() )
            return false; // Sender does not exist.
    }
    DCOPSignalConnection *c = new DCOPSignalConnection;
    c->sender = sender;
    c->senderObj = senderObj;
    c->signal = signal;
    c->recvObj = receiverObj;
    c->slot = slot;
    c->senderOwner = owner;
    signalConnections.append( c );
    updateMatches();
    return true;
}

bool DCOPClientPrivate::disconnectSignal( const QCString &sender, const QCString &senderObj,
                                          const QCString &signal, const QCString &receiverObj,
                                          const QCString &slot )
{
    bool result = false;
    DCOPSignalConnection *c = signalConnections.first();
    while ( c ) {
        bool match;
        if ( sender.isEmpty() && signal.isEmpty() )
            // all of the object's connections
            match = receiverObj.isEmpty() || c->recvObj == receiverObj;
        else
            match = c->signal == signal && c->sender == sender
                    && ( senderObj.isEmpty() || c->senderObj == senderObj )
                    && ( receiverObj.isEmpty() || c->recvObj == receiverObj )
                    && ( slot.isEmpty() || c->slot == slot );
        if ( match ) {
            result = true;
            signalConnections.remove();
            c = signalConnections.current();
        } else {
            c = signalConnections.next();
        }
    }
    if ( sender.isEmpty() && signal.isEmpty() )
        result = true;
    updateMatches();
    return result;
}

// The bus sends what the connections, the notifications need
void DCOPClientPrivate::updateMatches()
{
    if ( !conn )
        return;
    bool wantSignal = !signalConnections.isEmpty();
    bool wantOwner = notifications > 0;
    for ( DCOPSignalConnection *c = signalConnections.first(); c && !wantOwner; c = signalConnections.next() )
        if ( !c->senderOwner.isEmpty() )
            wantOwner = true;

    // (not waited for: the bus takes this client's messages in order)
    if ( wantSignal != signalMatch ) {
        QCString rule = "type='signal',interface='" + QCString( DCOPInterface )
                        + "',member='Signal',path='" + signalPath() + "'";
        if ( wantSignal )
            dbus_bus_add_match( conn, rule.data(), 0 );
        else
            dbus_bus_remove_match( conn, rule.data(), 0 );
        signalMatch = wantSignal;
    }
    if ( wantOwner != ownerMatch ) {
        QCString ns = busPrefix();
        ns.truncate( ns.length() - 1 );
        QCString rule = "type='signal',sender='" DBUS_SERVICE_DBUS "',interface='" DBUS_INTERFACE_DBUS
                        "',member='NameOwnerChanged',arg0namespace='" + ns + "'";
        if ( wantOwner )
            dbus_bus_add_match( conn, rule.data(), 0 );
        else
            dbus_bus_remove_match( conn, rule.data(), 0 );
        ownerMatch = wantOwner;
    }
    dbus_connection_flush( conn );
}

static QCString readCString( QDataStream &s )
{
    QCString r;
    s >> r;
    return r;
}

bool DCOPClientPrivate::serverReceive( const QCString &obj, const QCString &fun, const QByteArray &data,
                                       QCString &replyType, QByteArray &replyData )
{
    bool ok = false;
    QDataStream args( data, IO_ReadOnly );
    QDataStream reply( replyData, IO_WriteOnly );

    if ( obj == "emit" ) {
        // "object#signal"
        QCString senderObj, signal = fun;
        int i = signal.find( '#' );
        if ( i > -1 ) {
            senderObj = signal.left( i );
            signal = signal.mid( i + 1 );
        }
        emitSignal( appId, senderObj, signal, data );
        replyType = "void";
        ok = true;
    } else if ( fun == "registerAs(QCString)" ) {
        if ( !args.atEnd() ) {
            QCString app = readCString( args );
            if ( !app.isEmpty() ) {
                replyType = "QCString";
                reply << requestName( app );
                ok = true;
            }
        }
    } else if ( fun == "registeredApplications()" ) {
        replyType = "QCStringList";
        reply << applications();
        ok = true;
    } else if ( fun == "isApplicationRegistered(QCString)" ) {
        if ( !args.atEnd() ) {
            QCString app = readCString( args );
            int b = !nameOwner( app ).isEmpty();
            replyType = "bool";
            reply << b;
            ok = true;
        }
    } else if ( fun == "setNotifications(bool)" ) {
        if ( !args.atEnd() ) {
            Q_INT8 notifyActive;
            args >> notifyActive;
            if ( notifyActive )
                notifications++;
            else if ( notifications > 0 )
                notifications--;
            updateMatches();
            replyType = "void";
            ok = true;
        }
    } else if ( fun == "setDaemonMode(bool)" ) {
        // a second name: dcopserver --suicide ends the session without
        // waiting for the daemons
        if ( !args.atEnd() ) {
            Q_INT8 daemon;
            args >> daemon;
            QCString name = daemonNameOf( uniqueName );
            if ( daemon )
                dbus_bus_request_name( conn, name.data(), DBUS_NAME_FLAG_DO_NOT_QUEUE, 0 );
            else
                dbus_bus_release_name( conn, name.data(), 0 );
            replyType = "void";
            ok = true;
        }
    } else if ( fun == "connectSignal(QCString,QCString,QCString,QCString,QCString,bool)" ) {
        if ( !args.atEnd() ) {
            QCString sender = readCString( args );
            QCString senderObj = readCString( args );
            QCString signal = readCString( args );
            QCString receiverObj = readCString( args );
            QCString slot = readCString( args );
            Q_INT8 Volatile;
            args >> Volatile;
            bool b = connectSignal( sender, senderObj, signal, receiverObj, slot, Volatile != 0 );
            replyType = "bool";
            reply << (Q_INT8) ( b ? 1 : 0 );
            ok = true;
        }
    } else if ( fun == "disconnectSignal(QCString,QCString,QCString,QCString,QCString)" ) {
        if ( !args.atEnd() ) {
            QCString sender = readCString( args );
            QCString senderObj = readCString( args );
            QCString signal = readCString( args );
            QCString receiverObj = readCString( args );
            QCString slot = readCString( args );
            bool b = disconnectSignal( sender, senderObj, signal, receiverObj, slot );
            replyType = "bool";
            reply << (Q_INT8) ( b ? 1 : 0 );
            ok = true;
        }
    }
    // what came while waiting for the bus
    scheduleDrain();
    return ok;
}


static DCOPClient* dcop_main_client = 0;

DCOPClient* DCOPClient::mainClient()
{
    return dcop_main_client;
}

void DCOPClient::setMainClient( DCOPClient* client )
{
    dcop_main_client = client;
}


DCOPClient::DCOPClient()
{
    d = new DCOPClientPrivate;
    d->parent = this;
    d->conn = 0;
    d->key = 0;
    d->currentKey = 0;
    d->currentKeySaved = 0;
    d->appId = 0;
    d->notifier = 0L;
    d->non_blocking_call_lock = false;
    d->registered = false;
    d->foreign_server = true;
    d->accept_calls = true;
    d->accept_calls_override = false;
    d->qt_bridge_enabled = true;
    d->transactionList = 0L;
    d->transaction = false;
    d->transactionId = 0;
    d->opcode = 0;
    d->currentMsg = 0;
    d->notifications = 0;
    d->terminated = false;
    d->ownerMatch = false;
    d->signalMatch = false;
    d->signalConnections.setAutoDelete( true );
    QObject::connect( &d->postMessageTimer, SIGNAL( timeout() ), this, SLOT( processPostedMessagesInternal() ) );
    QObject::connect( &d->eventLoopTimer, SIGNAL( timeout() ), this, SLOT( eventLoopTimeout() ) );
    QObject::connect( &d->drainTimer, SIGNAL( timeout() ), this, SLOT( drainQueue() ) );

    if ( !mainClient() )
        setMainClient( this );
}

DCOPClient::~DCOPClient()
{
    if ( d->conn )
        detach();

    if (d->registered)
        unregisterLocalClient( d->appId );

    delete d->notifier;
    delete d->transactionList;
    for ( DCOPClientMessage *msg = d->messages.first(); msg; msg = d->messages.next() )
        if ( msg->msg )
            dbus_message_unref( msg->msg );
    d->messages.setAutoDelete(true);
    delete d;

    if ( mainClient() == this )
        setMainClient( 0 );
}

void DCOPClient::setServerAddress(const QCString &addr)
{
    QCString env = "DCOPSERVER=" + addr;
    putenv(strdup(env.data()));
    delete [] DCOPClientPrivate::serverAddr;
    DCOPClientPrivate::serverAddr = qstrdup( addr.data() );
}

bool DCOPClient::attach()
{
    if (!attachInternal( true ))
       if (!attachInternal( true ))
          return false; // Try two times!
    return true;
}

void DCOPClient::bindToApp()
{
    // check if we have a qApp instantiated.  If we do,
    // we can create a QSocketNotifier and use it for receiving data.
    if (qApp) {
        if ( d->notifier )
            delete d->notifier;
        d->notifier = new QSocketNotifier(socket(),
                                          QSocketNotifier::Read, 0, 0);
        QObject::connect(d->notifier, SIGNAL(activated(int)),
                SLOT(processSocketData(int)));
    }
}

void DCOPClient::suspend()
{
#ifdef Q_WS_WIN //TODO: remove (win32 ports sometimes do not create notifiers)
    if (!d->notifier)
        return;
#endif
    assert(d->notifier); // Suspending makes no sense if we didn't had a qApp yet
    d->notifier->setEnabled(false);
}

void DCOPClient::resume()
{
#ifdef Q_WS_WIN //TODO: remove
    if (!d->notifier)
        return;
#endif
    assert(d->notifier); // Should never happen
    d->notifier->setEnabled(true);
    d->scheduleDrain(); // what was read already
}

bool DCOPClient::isSuspended() const
{
#if defined(Q_WS_WIN) || defined(Q_WS_MAC) //TODO: REMOVE
    if (!d->notifier)
        return false;
#endif
    return !d->notifier->isEnabled();
}

bool DCOPClient::attachInternal( bool registerAsAnonymous )
{
    if ( isAttached() )
        detach();

    static bool threads = dbus_threads_init_default();
    (void) threads;

    DBusError error;
    dbus_error_init( &error );
    DBusConnection *conn = 0;
    // a bus address given (--dcopserver, $DCOPSERVER); not an address of
    // the old DCOP server (local/..., tcp/...): the session bus
    QCString address = d->serverAddr ? QCString( d->serverAddr ) : QCString( ::getenv( "DCOPSERVER" ) );
    if ( !address.isEmpty() && address.contains( ':' ) && address.contains( '=' )
         && strncmp( address.data(), "local/", 6 ) != 0 && strncmp( address.data(), "tcp/", 4 ) != 0 ) {
        conn = dbus_connection_open_private( address.data(), &error );
        if ( conn && !dbus_bus_register( conn, &error ) ) {
            dbus_connection_close( conn );
            dbus_connection_unref( conn );
            conn = 0;
        }
    } else {
        conn = dbus_bus_get_private( DBUS_BUS_SESSION, &error );
    }
    if ( !conn ) {
        QString why = QString::fromLatin1( "Could not connect to the session bus: " )
                      + QString::fromLocal8Bit( error.message ? error.message : "" );
        qDebug( "DCOPClient::attachInternal. Attach failed %s", why.local8Bit().data() );
        dbus_error_free( &error );
        emit attachFailed( why );
        return false;
    }
    dbus_connection_set_exit_on_disconnect( conn, FALSE );
    d->conn = conn;
    d->uniqueName = dbus_bus_get_unique_name( conn );
    d->key = keyOf( d->uniqueName );
    d->ownerMatch = d->signalMatch = false;
    // the session bus is the user's own
    d->foreign_server = false;
    if (!d->accept_calls_override)
        d->accept_calls = true;

    d->terminated = false;
    bindToApp();
    // the end of the session, always
    QCString rule = "type='signal',interface='" + QCString( DCOPInterface ) + "',member='"
                    + DCOPTerminate + "',path='" + signalPath() + "'";
    dbus_bus_add_match( conn, rule.data(), 0 );
    d->updateMatches();

    if ( registerAsAnonymous )
        registerAs( "anonymous", true );

    return true;
}


bool DCOPClient::detach()
{
    if ( d->conn ) {
        dbus_connection_close( d->conn );
        dbus_connection_unref( d->conn );
        d->conn = 0;
    }

    if (d->registered)
        unregisterLocalClient(d->appId);

    delete d->notifier;
    d->notifier = 0L;
    d->registered = false;
    d->foreign_server = true;
    d->busName = 0;
    d->uniqueName = 0;
    d->ownerMatch = d->signalMatch = false;
    // the DCOP server forgot a client's connections and notifications
    d->signalConnections.clear();
    d->notifications = 0;

    // the calls that await replies fail (the asynchronous ones without a slot)
    DCOPClient::ReplyStruct *rs;
    while ( ( rs = d->pendingReplies.take( 0 ) ) ) {
        rs->status = ReplyStruct::Failed;
        rs->transactionId = 0;
        if ( !rs->replySlot.isEmpty() ) {
            delete rs->replyType;
            delete rs->replyData;
            delete rs;
        }
    }
    return true;
}

static void (*dcop_server_lost)() = 0;

void DCOPClient::setServerLostHandler( void (*handler)() )
{
    dcop_server_lost = handler;
}

void DCOPClient::detachLost()
{
    if ( !d->conn || ( dbus_connection_get_is_connected( d->conn ) && !d->terminated ) )
        return;
    detach();
    if ( dcop_server_lost )
        (*dcop_server_lost)();
}

bool DCOPClient::isAttached() const
{
    return d->conn && dbus_connection_get_is_connected( d->conn );
}

bool DCOPClient::isAttachedToForeignServer() const
{
    return isAttached() && d->foreign_server;
}

bool DCOPClient::acceptCalls() const
{
    return isAttached() && d->accept_calls;
}

void DCOPClient::setAcceptCalls(bool b)
{
    d->accept_calls = b;
    d->accept_calls_override = true;
}

bool DCOPClient::qtBridgeEnabled()
{
    return d->qt_bridge_enabled;
}

void DCOPClient::setQtBridgeEnabled(bool b)
{
    d->qt_bridge_enabled = b;
}

QCString DCOPClient::registerAs( const QCString &appId, bool addPID )
{
    QCString result;

    QCString _appId = appId;

    if (addPID) {
        QCString pid;
        pid.sprintf("-%d", getpid());
        _appId = _appId + pid;
    }

    if( d->appId == _appId )
        return d->appId;

#if 0 // no need to detach, dcopserver can handle renaming
    // Detach before reregistering.
    if ( isRegistered() ) {
        detach();
    }
#endif

    if ( !isAttached() ) {
        if (!attachInternal( false ))
            if (!attachInternal( false ))
                return result; // Try two times
    }

    // register the application identifier with the server
    QCString replyType;
    QByteArray data, replyData;
    QDataStream arg( data, IO_WriteOnly );
    arg << _appId;
    if ( call( "DCOPServer", "", "registerAs(QCString)", data, replyType, replyData ) ) {
        QDataStream reply( replyData, IO_ReadOnly );
        reply >> result;
    }

    d->appId = result;
    d->registered = !result.isNull();

    if (d->registered)
        registerLocalClient( d->appId, this );

    return result;
}

bool DCOPClient::isRegistered() const
{
    return d->registered;
}


QCString DCOPClient::appId() const
{
    return d->appId;
}


int DCOPClient::socket() const
{
    int fd = 0;
    if ( d->conn && !dbus_connection_get_unix_fd( d->conn, &fd ) )
        fd = 0;
    return fd;
}

static inline bool isIdentChar( char x )
{                                                // Avoid bug in isalnum
    return x == '_' || (x >= '0' && x <= '9') ||
         (x >= 'a' && x <= 'z') || (x >= 'A' && x <= 'Z');
}

QCString DCOPClient::normalizeFunctionSignature( const QCString& fun ) {
    if ( fun.isEmpty() )                                // nothing to do
        return fun.copy();
    QCString result( fun.size() );
    char *from        = fun.data();
    char *to        = result.data();
    char *first = to;
    char last = 0;
    while ( true ) {
        while ( *from && isspace(*from) )
            from++;
        if ( last && isIdentChar( last ) && isIdentChar( *from ) )
            *to++ = 0x20;
        while ( *from && !isspace(*from) ) {
            last = *from++;
            *to++ = last;
        }
        if ( !*from )
            break;
    }
    if ( to > first && *(to-1) == 0x20 )
        to--;
    *to = '\0';
    result.resize( (int)((long)to - (long)result.data()) + 1 );
    return result;
}


QCString DCOPClient::senderId() const
{
    return d->senderId;
}


bool DCOPClient::send(const QCString &remApp, const QCString &remObjId,
                      const QCString &remFun, const QByteArray &data)
{
    if (remApp.isEmpty())
       return false;
    DCOPClient *localClient = findLocalClient( remApp );

    if ( localClient  ) {
        bool saveTransaction = d->transaction;
        Q_INT32 saveTransactionId = d->transactionId;
        QCString saveSenderId = d->senderId;

        d->senderId = 0; // Local call
        QCString replyType;
        QByteArray replyData;
        (void) localClient->receive(  remApp, remObjId, remFun, data, replyType, replyData );

        d->transaction = saveTransaction;
        d->transactionId = saveTransactionId;
        d->senderId = saveSenderId;
        // send() returns true if the data could be send to the DCOPServer,
        // regardles of receiving the data on the other application.
        // So we assume the data is successfully send to the (virtual) server
        // and return true in any case.
        return true;
    }

    if ( !isAttached() )
        return false;

    QCString fun = normalizeFunctionSignature( remFun );
    if ( remApp == "DCOPServer" ) {
        QCString replyType;
        QByteArray replyData;
        d->serverReceive( remObjId, fun, data, replyType, replyData );
        return true;
    }

    QCStringList targets;
    if ( remApp[remApp.length()-1] == '*' ) {
        // a multicast: to every application whose id begins so
        int l = remApp.length() - 1;
        QCStringList apps = d->applications();
        for ( QCStringList::ConstIterator it = apps.begin(); it != apps.end(); ++it )
            if ( !l || strncmp( (*it).data(), remApp.data(), l ) == 0 )
                targets.append( *it );
    } else {
        targets.append( remApp );
    }

    bool ok = true;
    for ( QCStringList::ConstIterator it = targets.begin(); it != targets.end(); ++it ) {
        // DCOPSend always uses the magic key 1
        DBusMessage *m = d->newCall( DCOPSend, *it, remObjId, fun, data, 1 );
        if ( !m || !d->sendMessage( m ) )
            ok = false;
        if ( m )
            dbus_message_unref( m );
    }
    return ok;
}

bool DCOPClient::send(const QCString &remApp, const QCString &remObjId,
                      const QCString &remFun, const QString &data)
{
    QByteArray ba;
    QDataStream ds(ba, IO_WriteOnly);
    ds << data;
    return send(remApp, remObjId, remFun, ba);
}

bool DCOPClient::findObject(const QCString &remApp, const QCString &remObj,
                            const QCString &remFun, const QByteArray &data,
                            QCString &foundApp, QCString &foundObj,
                            bool useEventLoop)
{
    return findObject( remApp, remObj, remFun, data, foundApp, foundObj, useEventLoop, -1 );
}

bool DCOPClient::findObject(const QCString &remApp, const QCString &remObj,
                            const QCString &remFun, const QByteArray &data,
                            QCString &foundApp, QCString &foundObj,
                            bool useEventLoop, int timeout)
{
    QCStringList appList;
    QCString app = remApp;
    if (app.isEmpty())
        app = "*";

    foundApp = 0;
    foundObj = 0;

    if (app[app.length()-1] == '*')
    {
        // Find all apps that match 'app'.
        // NOTE: It would be more efficient to do the filtering in
        // the dcopserver itself.
        int len = app.length()-1;
        QCStringList apps=registeredApplications();
        for( QCStringList::ConstIterator it = apps.begin();
            it != apps.end();
            ++it)
        {
            if ( strncmp( (*it).data(), app.data(), len) == 0)
                appList.append(*it);
        }
    }
    else
    {
        appList.append(app);
    }

    // We do all the local clients in phase1 and the rest in phase2
    for(int phase=1; phase <= 2; phase++)
    {
      for( QCStringList::ConstIterator it = appList.begin();
           it != appList.end();
           ++it)
      {
        QCString remApp = *it;
        QCString replyType;
        QByteArray replyData;
        bool result = false;
        DCOPClient *localClient = findLocalClient( remApp );

        if ( (phase == 1) && localClient ) {
            // In phase 1 we do all local clients
            bool saveTransaction = d->transaction;
            Q_INT32 saveTransactionId = d->transactionId;
            QCString saveSenderId = d->senderId;

            d->senderId = 0; // Local call
            result = localClient->find(  remApp, remObj, remFun, data, replyType, replyData );

            Q_INT32 id = localClient->transactionId();
            if (id) {
                // Call delayed. We have to wait till it has been processed.
                do {
                    QApplication::eventLoop()->processEvents( QEventLoop::WaitForMore);
                } while( !localClient->isLocalTransactionFinished(id, replyType, replyData));
                result = true;
            }
            d->transaction = saveTransaction;
            d->transactionId = saveTransactionId;
            d->senderId = saveSenderId;
        }
        else if ((phase == 2) && !localClient)
        {
            // In phase 2 we do the other clients
            result = callInternal(remApp, remObj, remFun, data,
                     replyType, replyData, useEventLoop, timeout, DCOPFind);
        }

        if (result)
        {
            if (replyType == "DCOPRef")
            {
                DCOPRef ref;
                QDataStream reply( replyData, IO_ReadOnly );
                reply >> ref;

                if (ref.app() == remApp) // Consistency check
                {
                    // replyType contains objId.
                    foundApp = ref.app();
                    foundObj = ref.object();
                    return true;
                }
            }
        }
      }
    }
    return false;
}

bool DCOPClient::process(const QCString &, const QByteArray &,
                         QCString&, QByteArray &)
{
    return false;
}

bool DCOPClient::isApplicationRegistered( const QCString& remApp)
{
    QCString replyType;
    QByteArray data, replyData;
    QDataStream arg( data, IO_WriteOnly );
    arg << remApp;
    int result = false;
    if ( call( "DCOPServer", "", "isApplicationRegistered(QCString)", data, replyType, replyData ) ) {
        QDataStream reply( replyData, IO_ReadOnly );
        reply >> result;
    }
    return result;
}

QCStringList DCOPClient::registeredApplications()
{
    QCString replyType;
    QByteArray data, replyData;
    QCStringList result;
    if ( call( "DCOPServer", "", "registeredApplications()", data, replyType, replyData ) ) {
        QDataStream reply( replyData, IO_ReadOnly );
        reply >> result;
    }
    return result;
}

QCStringList DCOPClient::remoteObjects( const QCString& remApp, bool *ok )
{
    QCString replyType;
    QByteArray data, replyData;
    QCStringList result;
    if ( ok )
        *ok = false;
    if ( call( remApp, "DCOPClient", "objects()", data, replyType, replyData ) ) {
        QDataStream reply( replyData, IO_ReadOnly );
        reply >> result;
        if ( ok )
            *ok = true;
    }
    return result;
}

QCStringList DCOPClient::remoteInterfaces( const QCString& remApp, const QCString& remObj, bool *ok  )
{
    QCString replyType;
    QByteArray data, replyData;
    QCStringList result;
    if ( ok )
        *ok = false;
    if ( call( remApp, remObj, "interfaces()", data, replyType, replyData ) && replyType == "QCStringList") {
        QDataStream reply( replyData, IO_ReadOnly );
        reply >> result;
        if ( ok )
            *ok = true;
    }
    return result;
}

QCStringList DCOPClient::remoteFunctions( const QCString& remApp, const QCString& remObj, bool *ok  )
{
    QCString replyType;
    QByteArray data, replyData;
    QCStringList result;
    if ( ok )
        *ok = false;
    if ( call( remApp, remObj, "functions()", data, replyType, replyData ) && replyType == "QCStringList") {
        QDataStream reply( replyData, IO_ReadOnly );
        reply >> result;
        if ( ok )
            *ok = true;
    }
    return result;
}

void DCOPClient::setNotifications(bool enabled)
{
    QByteArray data;
    QDataStream ds(data, IO_WriteOnly);
    ds << static_cast<Q_INT8>(enabled);

    QCString replyType;
    QByteArray reply;
    if (!call("DCOPServer", "", "setNotifications( bool )", data, replyType, reply))
        qWarning("I couldn't enable notifications at the dcopserver!");
}

void DCOPClient::setDaemonMode( bool daemonMode )
{
    QByteArray data;
    QDataStream ds(data, IO_WriteOnly);
    ds << static_cast<Q_INT8>( daemonMode );

    QCString replyType;
    QByteArray reply;
    if (!call("DCOPServer", "", "setDaemonMode(bool)", data, replyType, reply))
        qWarning("I couldn't enable daemon mode at the dcopserver!");
}



/*
  DCOP <-> Qt bridge

  ********************************************************************************
 */
static void fillQtObjects( QCStringList& l, QObject* o, QCString path )
{
    if ( !path.isEmpty() )
        path += '/';

    int unnamed = 0;
    const QObjectList *list = o ? o->children() : QObject::objectTrees();
    if ( list ) {
        QObjectListIt it( *list );
        QObject *obj;
        while ( (obj=it.current()) ) {
            ++it;
             QCString n = obj->name();
             if ( n == "unnamed" || n.isEmpty() )
             {
                 n.sprintf("%p", (void *) obj);
                 n = QString("unnamed%1(%2, %3)").arg(++unnamed).arg(obj->className()).arg(n).latin1();
             }
             QCString fn = path + n;
             l.append( fn );
             if ( obj->children() )
                 fillQtObjects( l, obj, fn );
        }
    }
}

namespace
{
struct O
{
    O(): o(0) {}
    O ( const QCString& str, QObject* obj ):s(str), o(obj){}
    QCString s;
    QObject* o;
};
} // namespace

static void fillQtObjectsEx( QValueList<O>& l, QObject* o, QCString path )
{
    if ( !path.isEmpty() )
        path += '/';

    int unnamed = 0;
    const QObjectList *list = o ? o->children() : QObject::objectTrees();
    if ( list ) {
        QObjectListIt it( *list );
        QObject *obj;
        while ( (obj=it.current()) ) {
            ++it;
            QCString n = obj->name();
            if ( n == "unnamed" || n.isEmpty() )
             {
                 n.sprintf("%p", (void *) obj);
                 n = QString("unnamed%1(%2, %3)").arg(++unnamed).arg(obj->className()).arg(n).latin1();
             }
            QCString fn = path + n;
            l.append( O( fn, obj ) );
            if ( obj->children() )
                fillQtObjectsEx( l, obj, fn );
        }
    }
}


static QObject* findQtObject( QCString id )
{
    QRegExp expr( id );
    QValueList<O> l;
    fillQtObjectsEx( l, 0, "qt" );
    // Prefer an exact match, but fall-back on the first that contains the substring
    QObject* firstContains = 0L;
    for ( QValueList<O>::ConstIterator it = l.begin(); it != l.end(); ++it ) {
        if ( (*it).s == id ) // exact match
            return (*it).o;
        if ( !firstContains && (*it).s.contains( expr ) ) {
            firstContains = (*it).o;
        }
    }
    return firstContains;
}

static QCStringList  findQtObjects( QCString id )
{
    QRegExp expr( id );
    QValueList<O> l;
    fillQtObjectsEx( l, 0, "qt" );
    QCStringList result;
    for ( QValueList<O>::ConstIterator it = l.begin(); it != l.end(); ++it ) {
        if ( (*it).s.contains( expr ) )
            result << (*it).s;
    }
    return result;
}

static bool receiveQtObject( const QCString &objId, const QCString &fun, const QByteArray &data,
                            QCString& replyType, QByteArray &replyData)
{
    if  ( objId == "qt" ) {
        if ( fun == "interfaces()" ) {
            replyType = "QCStringList";
            QDataStream reply( replyData, IO_WriteOnly );
            QCStringList l;
            l << "DCOPObject";
            l << "Qt";
            reply << l;
            return true;
        } else if ( fun == "functions()" ) {
            replyType = "QCStringList";
            QDataStream reply( replyData, IO_WriteOnly );
            QCStringList l;
            l << "QCStringList functions()";
            l << "QCStringList interfaces()";
            l << "QCStringList objects()";
            l << "QCStringList find(QCString)";
            reply << l;
            return true;
        } else if ( fun == "objects()" ) {
            replyType = "QCStringList";
            QDataStream reply( replyData, IO_WriteOnly );
            QCStringList l;
            fillQtObjects( l, 0, "qt" );
            reply << l;
            return true;
        } else if ( fun == "find(QCString)" ) {
            QDataStream ds( data, IO_ReadOnly );
            QCString id;
            ds >> id ;
            replyType = "QCStringList";
            QDataStream reply( replyData, IO_WriteOnly );
            reply << findQtObjects( id ) ;
            return true;
        }
    } else if ( objId.left(3) == "qt/" ) {
        QObject* o = findQtObject( objId );
        if ( !o )
            return false;
        if ( fun == "functions()" ) {
            replyType = "QCStringList";
            QDataStream reply( replyData, IO_WriteOnly );
            QCStringList l;
            l << "QCStringList functions()";
            l << "QCStringList interfaces()";
            l << "QCStringList properties()";
            l << "bool setProperty(QCString,QVariant)";
            l << "QVariant property(QCString)";
            QStrList lst = o->metaObject()->slotNames( true );
            int i = 0;
            for ( QPtrListIterator<char> it( lst ); it.current(); ++it ) {
                if ( o->metaObject()->slot( i++, true )->access != QMetaData::Public )
                    continue;
                QCString slot = it.current();
                if ( slot.contains( "()" ) ) {
                    slot.prepend("void ");
                    l <<  slot;
                }
            }
            reply << l;
            return true;
        } else if ( fun == "interfaces()" ) {
            replyType = "QCStringList";
            QDataStream reply( replyData, IO_WriteOnly );
            QCStringList l;
            QMetaObject *meta = o->metaObject();
            while ( meta ) {
                l.prepend( meta->className() );
                meta = meta->superClass();
            }
            reply << l;
            return true;
        } else if ( fun == "properties()" ) {
            replyType = "QCStringList";
            QDataStream reply( replyData, IO_WriteOnly );
            QCStringList l;
            QStrList lst = o->metaObject()->propertyNames( true );
            for ( QPtrListIterator<char> it( lst ); it.current(); ++it ) {
                QMetaObject *mo = o->metaObject();
                const QMetaProperty* p = mo->property( mo->findProperty( it.current(), true ), true );
                if ( !p )
                    continue;
                QCString prop = p->type();
                prop += ' ';
                prop += p->name();
                if ( !p->writable() )
                    prop += " readonly";
                l << prop;
            }
            reply << l;
            return true;
        } else if ( fun == "property(QCString)" ) {
            replyType = "QVariant";
            QDataStream ds( data, IO_ReadOnly );
            QCString name;
            ds >> name ;
            QVariant result = o->property(  name );
            QDataStream reply( replyData, IO_WriteOnly );
            reply << result;
            return true;
        } else if ( fun == "setProperty(QCString,QVariant)" ) {
            QDataStream ds( data, IO_ReadOnly );
            QCString name;
            QVariant value;
            ds >> name >> value;
            replyType = "bool";
            QDataStream reply( replyData, IO_WriteOnly );
            reply << (Q_INT8) o->setProperty( name, value );
            return true;
        } else {
            int slot = o->metaObject()->findSlot( fun, true );
            if ( slot != -1 ) {
                replyType = "void";
                QUObject uo[ 1 ];
                o->qt_invoke( slot, uo );
                return true;
            }
        }


    }
    return false;
}


/*
  ********************************************************************************
  End of DCOP <-> Qt bridge
 */


bool DCOPClient::receive(const QCString &/*app*/, const QCString &objId,
                         const QCString &fun, const QByteArray &data,
                         QCString& replyType, QByteArray &replyData)
{
    d->transaction = false; // Assume no transaction.
    if ( objId == "DCOPClient" ) {
        if ( fun == "objects()" ) {
            replyType = "QCStringList";
            QDataStream reply( replyData, IO_WriteOnly );
            QCStringList l;
            if (d->qt_bridge_enabled)
            {
               l << "qt"; // the Qt bridge object
            }
            if ( kde_dcopObjMap ) {
                QMap<QCString, DCOPObject *>::ConstIterator it( kde_dcopObjMap->begin());
                for (; it != kde_dcopObjMap->end(); ++it) {
                    if ( !it.key().isEmpty() ) {
                        if ( it.key() == d->defaultObject )
                            l << "default";
                        l << it.key();
                    }
                }
            }
            reply << l;
            return true;
        }
    }

    if ( objId.isEmpty() || objId == "DCOPClient" ) {
        if ( fun == "applicationRegistered(QCString)" ) {
            QDataStream ds( data, IO_ReadOnly );
            QCString r;
            ds >> r;
            emit applicationRegistered( r );
            return true;
        } else if ( fun == "applicationRemoved(QCString)" ) {
            QDataStream ds( data, IO_ReadOnly );
            QCString r;
            ds >> r;
            emit applicationRemoved( r );
            return true;
        }

        if ( process( fun, data, replyType, replyData ) )
            return true;
        // fall through and send to defaultObject if available

    } else if (d->qt_bridge_enabled &&
               (objId == "qt" || objId.left(3) == "qt/") ) { // dcop <-> qt bridge
        return receiveQtObject( objId, fun, data, replyType, replyData );
    }

    if ( objId.isEmpty() || objId == "default" ) {
        if ( !d->defaultObject.isEmpty() && DCOPObject::hasObject( d->defaultObject ) ) {
            DCOPObject *objPtr = DCOPObject::find( d->defaultObject );
            objPtr->setCallingDcopClient(this);
            if (objPtr->process(fun, data, replyType, replyData))
                return true;
        }

        // fall through and send to object proxies
    }

    if (!objId.isEmpty() && objId[objId.length()-1] == '*') {
        // handle a multicast to several objects.
        // doesn't handle proxies currently.  should it?
        QPtrList<DCOPObject> matchList =
            DCOPObject::match(objId.left(objId.length()-1));
        for (DCOPObject *objPtr = matchList.first();
             objPtr != 0L; objPtr = matchList.next()) {
            objPtr->setCallingDcopClient(this);
            if (!objPtr->process(fun, data, replyType, replyData))
                return false;
        }
        return true;
    } else if (!DCOPObject::hasObject(objId)) {
        if ( DCOPObjectProxy::proxies ) {
            for ( QPtrListIterator<DCOPObjectProxy> it( *DCOPObjectProxy::proxies ); it.current();  ++it ) {
                // TODO: it.current()->setCallingDcopClient(this);
                if ( it.current()->process( objId, fun, data, replyType, replyData ) )
                    return true;
            }
        }
        return false;

    } else {
        DCOPObject *objPtr = DCOPObject::find(objId);
        objPtr->setCallingDcopClient(this);
        if (!objPtr->process(fun, data, replyType, replyData)) {
            // obj doesn't understand function or some other error.
            return false;
        }
    }

    return true;
}

// Check if the function result is a bool with the value "true"
// If so set the function result to DCOPRef pointing to (app,objId) and
// return true. Return false otherwise.
static bool findResultOk(QCString &replyType, QByteArray &replyData)
{
    Q_INT8 success; // Tsk.. why is there no operator>>(bool)?
    if (replyType != "bool") return false;

    QDataStream reply( replyData, IO_ReadOnly );
    reply >> success;

    if (!success) return false;
    return true;
}

// set the function result to DCOPRef pointing to (app,objId) and
// return true.
static bool findSuccess(const QCString &app, const QCString objId, QCString &replyType, QByteArray &replyData)
{
    DCOPRef ref(app, objId);
    replyType = "DCOPRef";

    replyData = QByteArray();
    QDataStream final_reply( replyData, IO_WriteOnly );
    final_reply << ref;
    return true;
}


bool DCOPClient::find(const QCString &app, const QCString &objId,
                      const QCString &fun, const QByteArray &data,
                      QCString& replyType, QByteArray &replyData)
{
    d->transaction = false; // Transactions are not allowed.
    if ( !app.isEmpty() && app != d->appId && app[app.length()-1] != '*') {
        qWarning("WEIRD! we somehow received a DCOP message w/a different appId");
        return false;
    }

    if (objId.isEmpty() || objId[objId.length()-1] != '*')
    {
        if (fun.isEmpty())
        {
            if (objId.isEmpty() || DCOPObject::hasObject(objId))
               return findSuccess(app, objId, replyType, replyData);
            return false;
        }
        // Message to application or single object...
        if (receive(app, objId, fun, data, replyType, replyData))
        {
            if (findResultOk(replyType, replyData))
                return findSuccess(app, objId, replyType, replyData);
        }
    }
    else {
        // handle a multicast to several objects.
        // doesn't handle proxies currently.  should it?
        QPtrList<DCOPObject> matchList =
            DCOPObject::match(objId.left(objId.length()-1));
        for (DCOPObject *objPtr = matchList.first();
             objPtr != 0L; objPtr = matchList.next())
        {
            replyType = 0;
            replyData = QByteArray();
            if (fun.isEmpty())
                return findSuccess(app, objPtr->objId(), replyType, replyData);
            objPtr->setCallingDcopClient(this);
            if (objPtr->process(fun, data, replyType, replyData))
                if (findResultOk(replyType, replyData))
                    return findSuccess(app, objPtr->objId(), replyType, replyData);
        }
    }
    return false;
}


bool DCOPClient::call(const QCString &remApp, const QCString &remObjId,
                      const QCString &remFun, const QByteArray &data,
                      QCString& replyType, QByteArray &replyData,
                      bool useEventLoop)
{
    return call( remApp, remObjId, remFun, data, replyType, replyData, useEventLoop, -1 );
}

bool DCOPClient::call(const QCString &remApp, const QCString &remObjId,
                      const QCString &remFun, const QByteArray &data,
                      QCString& replyType, QByteArray &replyData,
                      bool useEventLoop, int timeout)
{
    if (remApp.isEmpty())
        return false;
    DCOPClient *localClient = findLocalClient( remApp );

    if ( localClient ) {
        bool saveTransaction = d->transaction;
        Q_INT32 saveTransactionId = d->transactionId;
        QCString saveSenderId = d->senderId;

        d->senderId = 0; // Local call
        bool b = localClient->receive(  remApp, remObjId, remFun, data, replyType, replyData );
        
        Q_INT32 id = localClient->transactionId();
        if (id) {
           // Call delayed. We have to wait till it has been processed.
           do {
              QApplication::eventLoop()->processEvents( QEventLoop::WaitForMore);
           } while( !localClient->isLocalTransactionFinished(id, replyType, replyData));
           b = true;
        }
        d->transaction = saveTransaction;
        d->transactionId = saveTransactionId;
        d->senderId = saveSenderId;
        return b;
    }

    return callInternal(remApp, remObjId, remFun, data,
                        replyType, replyData, useEventLoop, timeout, DCOPCall);
}

void DCOPClient::asyncReplyReady()
{
    while( d->asyncReplyQueue.count() )
    {
        ReplyStruct *replyStruct = d->asyncReplyQueue.take(0);
        handleAsyncReply(replyStruct);
    }
}

int DCOPClient::callAsync(const QCString &remApp, const QCString &remObjId,
                const QCString &remFun, const QByteArray &data,
                QObject *callBackObj, const char *callBackSlot)
{
    QCString replyType;
    QByteArray replyData;

    ReplyStruct *replyStruct = new ReplyStruct;
    replyStruct->replyType = new QCString;
    replyStruct->replyData = new QByteArray;
    replyStruct->replyObject = callBackObj;
    replyStruct->replySlot = callBackSlot;
    replyStruct->replyId = ++d->transactionId;
    if (d->transactionId < 0)  // Ensure that ids > 0
        d->transactionId = 0;

    // (DCOP failed at once for an application not there)
    bool b = remApp == "DCOPServer" || findLocalClient( remApp ) || isApplicationRegistered( remApp );
    if ( b )
        b = callInternal(remApp, remObjId, remFun, data,
                         replyStruct, false, -1, DCOPCall);
    if (!b)
    {
        delete replyStruct->replyType;
        delete replyStruct->replyData;
        delete replyStruct;
        return 0;
    }

    if (replyStruct->transactionId == 0)
    {
        // Call is finished already
        QTimer::singleShot(0, this, SLOT(asyncReplyReady()));
        d->asyncReplyQueue.append(replyStruct);
    }

    return replyStruct->replyId;
}

bool DCOPClient::callInternal(const QCString &remApp, const QCString &remObjId,
                      const QCString &remFun, const QByteArray &data,
                      QCString& replyType, QByteArray &replyData,
                      bool useEventLoop, int timeout, int minor_opcode)
{
    ReplyStruct replyStruct;
    replyStruct.replyType = &replyType;
    replyStruct.replyData = &replyData;
    return callInternal(remApp, remObjId, remFun, data, &replyStruct, useEventLoop, timeout, minor_opcode);
}

bool DCOPClient::callInternal(const QCString &remApp, const QCString &remObjId,
                      const QCString &remFun, const QByteArray &data,
                      ReplyStruct *replyStruct,
                      bool useEventLoop, int timeout, int minor_opcode)
{
    if ( !isAttached() )
        return false;

    if ( remApp == "DCOPServer" ) {
        // what the DCOP server answered: answered here
        bool b = minor_opcode == DCOPCall
                 && d->serverReceive( remObjId, normalizeFunctionSignature( remFun ), data,
                                      *replyStruct->replyType, *replyStruct->replyData );
        replyStruct->status = b ? ReplyStruct::Ok : ReplyStruct::Failed;
        replyStruct->transactionId = 0;
        return b;
    }

    Q_UINT32 oldCurrentKey = d->currentKey;
    if ( !d->currentKey )
        d->currentKey = d->key; // no key yet, initiate new call

    DBusMessage *m = d->newCall( minor_opcode, remApp, remObjId, normalizeFunctionSignature( remFun ),
                                 data, d->currentKey );
    dbus_uint32_t serial = 0;
    bool sent = m && d->sendMessage( m, &serial );
    if ( m )
        dbus_message_unref( m );
    if ( !sent ) {
        d->currentKey = oldCurrentKey;
        return false;
    }

    replyStruct->serial = serial;
    replyStruct->transactionId = -1;
    d->pendingReplies.append( replyStruct );

    if ( !replyStruct->replySlot.isEmpty() ) {
        // asynchronous: its slot when the reply comes
        d->currentKey = oldCurrentKey;
        return true;
    }

    timeval time_start;
    int time_left = -1;
    if( timeout >= 0 )
    {
        gettimeofday( &time_start, NULL );
        time_left = timeout;
    }
    for(;;) {
        // what was read already, a nested call may have read it
        d->processQueue( replyStruct );
        if ( replyStruct->transactionId != -1 )
            break; // Call complete
        if ( !isAttached() )
            break;

        bool checkMessages = true;
        if ( useEventLoop
             ? d->notifier != NULL  // useEventLoop needs a socket notifier and a qApp
             : timeout >= 0 ) {     // !useEventLoop doesn't block only for timeout >= 0
            const int guiTimeout = 100;
            checkMessages = false;

            int msecs = useEventLoop
                ? guiTimeout  // timeout for the GUI refresh
                : time_left; // time remaining for the whole call
            fd_set fds;
            struct timeval tv;
            FD_ZERO( &fds );
            FD_SET( socket(), &fds );
            tv.tv_sec = msecs / 1000;
            tv.tv_usec = (msecs % 1000) * 1000;
            if ( select( socket() + 1, &fds, 0, 0, &tv ) <= 0 ) {
                if( useEventLoop && (timeout < 0 || time_left > guiTimeout)) {
                    // nothing was available, we got a timeout. Reactivate
                    // the GUI in blocked state.
                    bool old_lock = d->non_blocking_call_lock;
                    if ( !old_lock ) {
                        d->non_blocking_call_lock = true;
                        emit blockUserInput( true );
                    }
                    if( timeout >= 0 )
                        d->eventLoopTimer.start(time_left - guiTimeout, true);
                    qApp->enter_loop();
                    d->eventLoopTimer.stop();
                    if ( !old_lock ) {
                        d->non_blocking_call_lock = false;
                        emit blockUserInput( false );
                    }
                }
            }
            else
            {
                checkMessages = true;
            }
        }

        if( checkMessages && d->conn ) { // something is available (or: block for it)
            bool blocking = !useEventLoop && timeout < 0;
            if ( !dbus_connection_read_write( d->conn, blocking ? -1 : 0 ) ) {
                d->pendingReplies.removeRef( replyStruct );
                detach();
                d->currentKey = oldCurrentKey;
                return false;
            }
            d->processQueue( replyStruct );
        }

        if ( replyStruct->transactionId != -1 )
            break; // Call complete

        if( timeout < 0 )
            continue;
        timeval time_now;
        gettimeofday( &time_now, NULL );
        time_left = timeout -
                        ((time_now.tv_sec - time_start.tv_sec) * 1000) -
                        ((time_now.tv_usec - time_start.tv_usec) / 1000);
        if( time_left <= 0)
        {
             if (useEventLoop)
             {
                // Before we fail, check one more time if something is available
                time_left = 0;
                useEventLoop = false;
                continue;
             }
             break;
        }
    }

    if ( replyStruct->transactionId == -1 ) {
        // timed out, or the connection went: a later reply is dropped
        d->pendingReplies.removeRef( replyStruct );
        *(replyStruct->replyType) = QCString();
        *(replyStruct->replyData) = QByteArray();
        replyStruct->status = ReplyStruct::Failed;
        replyStruct->transactionId = 0;
    }

    // Wake up parent call, maybe it's reply is available already.
    if ( d->non_blocking_call_lock ) {
        qApp->exit_loop();
    }

    d->currentKey = oldCurrentKey;
    return replyStruct->status != ReplyStruct::Failed;
}

void DCOPClient::eventLoopTimeout()
{
    qApp->exit_loop();
}

void DCOPClient::processSocketData(int fd)
{
    // Make sure there is data to read!
    fd_set fds;
    timeval timeout;
    timeout.tv_sec = 0;
    timeout.tv_usec = 0;
    FD_ZERO(&fds);
    FD_SET(fd, &fds);
    int result = select(fd+1, &fds, 0, 0, &timeout);
    if (result == 0)
        return;

    if ( d->non_blocking_call_lock ) {
        if( qApp )
            qApp->exit_loop();
        return;
    }

    if ( !d->conn ) {
        if( d->notifier )
            d->notifier->deleteLater();
        d->notifier = 0;
        qWarning("received an error processing data from the session bus!");
        return;
    }

    if ( !dbus_connection_read_write( d->conn, 0 ) ) {
        detach();
        qWarning("received an error processing data from the session bus!");
        return;
    }
    d->processQueue( 0 );
}

void DCOPClient::setDefaultObject( const QCString& objId )
{
    d->defaultObject = objId;
}


QCString DCOPClient::defaultObject() const
{
    return d->defaultObject;
}

bool
DCOPClient::isLocalTransactionFinished(Q_INT32 id, QCString &replyType, QByteArray &replyData)
{
    DCOPClientPrivate::LocalTransactionResult *result = d->localTransActionList.take(id);
    if (!result)
        return false;
    
    replyType = result->replyType;
    replyData = result->replyData;
    delete result;

    return true;
}

DCOPClientTransaction *
DCOPClient::beginTransaction()
{
    if (d->opcode == DCOPSend)
        return 0;
    if (!d->transactionList)
        d->transactionList = new QPtrList<DCOPClientTransaction>;

    d->transaction = true;
    DCOPClientTransaction *trans = new DCOPClientTransaction();
    trans->senderId = d->senderId;
    trans->id = ++d->transactionId;
    if (d->transactionId < 0)  // Ensure that ids > 0
        d->transactionId = 0;
    trans->key = d->currentKey;
    trans->msg = d->currentMsg ? dbus_message_ref( d->currentMsg ) : 0;

    d->transactionList->append( trans );

    return trans;
}

Q_INT32
DCOPClient::transactionId() const
{
    if (d->transaction)
        return d->transactionId;
    else
        return 0;
}

void
DCOPClient::endTransaction( DCOPClientTransaction *trans, QCString& replyType,
                            QByteArray &replyData)
{
    if ( !trans )
        return;

    if ( !d->transactionList) {
        qWarning("Transaction unknown: No pending transactions!");
        return; // No pending transactions!
    }

    if ( !d->transactionList->removeRef( trans ) ) {
        qWarning("Transaction unknown: Not on list of pending transactions!");
        return; // Transaction
    }

    if (trans->senderId.isEmpty())
    {
        // Local transaction
        DCOPClientPrivate::LocalTransactionResult *result = new DCOPClientPrivate::LocalTransactionResult();
        result->replyType = replyType;
        result->replyData = replyData;

        d->localTransActionList.insert(trans->id, result);

        if ( trans->msg )
            dbus_message_unref( trans->msg );
        delete trans;

        return;
    }

    // the delayed reply to the call
    if ( trans->msg ) {
        if ( isAttached() )
            d->reply( trans->msg, true, replyType, replyData );
        dbus_message_unref( trans->msg );
    }
    delete trans;
}


void
DCOPClient::emitDCOPSignal( const QCString &object, const QCString &signal, const QByteArray &data)
{
    // We hack the sending object name into the signal name
    send("DCOPServer", "emit", object+"#"+normalizeFunctionSignature(signal), data);
}

void
DCOPClient::emitDCOPSignal( const QCString &signal, const QByteArray &data)
{
    emitDCOPSignal(0, signal, data);
}

bool
DCOPClient::connectDCOPSignal( const QCString &sender, const QCString &senderObj,
  const QCString &signal,
  const QCString &receiverObj, const QCString &slot, bool Volatile)
{
    QCString replyType;
    QByteArray data, replyData;
    Q_INT8 iVolatile = Volatile ? 1 : 0;

    QDataStream args(data, IO_WriteOnly );
    args << sender << senderObj << normalizeFunctionSignature(signal) << receiverObj << normalizeFunctionSignature(slot) << iVolatile;

    if (!call("DCOPServer", 0,
        "connectSignal(QCString,QCString,QCString,QCString,QCString,bool)",
        data, replyType, replyData))
    {
        return false;
    }

    if (replyType != "bool")
        return false;

    QDataStream reply(replyData, IO_ReadOnly );
    Q_INT8 result;
    reply >> result;
    return (result != 0);
}

bool
DCOPClient::connectDCOPSignal( const QCString &sender, const QCString &signal,
  const QCString &receiverObj, const QCString &slot, bool Volatile)
{
    return connectDCOPSignal( sender, 0, signal, receiverObj, slot, Volatile);
}

bool
DCOPClient::disconnectDCOPSignal( const QCString &sender, const QCString &senderObj,
  const QCString &signal,
  const QCString &receiverObj, const QCString &slot)
{
    QCString replyType;
    QByteArray data, replyData;

    QDataStream args(data, IO_WriteOnly );
    args << sender << senderObj << normalizeFunctionSignature(signal) << receiverObj << normalizeFunctionSignature(slot);

    if (!call("DCOPServer", 0,
        "disconnectSignal(QCString,QCString,QCString,QCString,QCString)",
        data, replyType, replyData))
    {
        return false;
    }

    if (replyType != "bool")
        return false;

    QDataStream reply(replyData, IO_ReadOnly );
    Q_INT8 result;
    reply >> result;
    return (result != 0);
}

bool
DCOPClient::disconnectDCOPSignal( const QCString &sender, const QCString &signal,
  const QCString &receiverObj, const QCString &slot)
{
    return disconnectDCOPSignal( sender, 0, signal, receiverObj, slot);
}

void
DCOPClient::setPriorityCall(bool b)
{
    if (b)
    {
       if (d->currentKey == 2)
          return;
       d->currentKeySaved = d->currentKey;
       d->currentKey = 2;
    }
    else
    {
       if (d->currentKey != 2)
          return;
       d->currentKey = d->currentKeySaved;
       if ( !d->messages.isEmpty() )
          d->postMessageTimer.start( 0, true ); // Process queued messages
    }
}



void
DCOPClient::emergencyClose()
{
    // (from a crash handler: no libdbus, only the socket, the bus then
    // drops the names)
    client_map_t *map = DCOPClient_CliMap;
    if (!map) return;
    QAsciiDictIterator<DCOPClient> it(*map);
    for ( ; it.current(); ++it ) {
        DCOPClient *cl = it.current();
        int fd = -1;
        if ( cl->d->conn && dbus_connection_get_unix_fd( cl->d->conn, &fd ) && fd >= 0 )
            ::shutdown( fd, SHUT_RDWR );
        cl->d->conn = 0L;
    }
}

const char *
DCOPClient::postMortemSender()
{
    if (!dcop_main_client)
        return "";
    if (dcop_main_client->d->senderId.isEmpty())
        return "";
    return dcop_main_client->d->senderId.data();
}

const char *
DCOPClient::postMortemObject()
{
    if (!dcop_main_client)
        return "";
    return dcop_main_client->d->objId.data();
}
const char *
DCOPClient::postMortemFunction()
{
    if (!dcop_main_client)
        return "";
    return dcop_main_client->d->function.data();
}

void DCOPClient::virtual_hook( int, void* )
{ /*BASE::virtual_hook( id, data );*/ }

#include <dcopclient.moc>

