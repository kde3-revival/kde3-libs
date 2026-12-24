/*
  dcoptest: DCOP over D-Bus, tested (see dcop.sh)

    dcoptest server NAME     a DCOP application NAME, object "obj"
    dcoptest kapp NAME       the same as a KApplication (exits when the
                             session ends: dcopserver_shutdown)
    dcoptest check SERVER    the checks against the server SERVER
    dcoptest echo APP TEXT   calls APP obj echo(TEXT), prints the reply

  Prints PASS/FAIL lines, and what the server sees (SLOT, REGISTERED, ...).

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

#include "dcoptest.h"

#include <qapplication.h>
#include <qdatetime.h>
#include <qtimer.h>

#include <dcopclient.h>
#include <dcopref.h>

#include <kapplication.h>
#include <kcmdlineargs.h>
#include <kaboutdata.h>

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static int failures = 0;

static void check( bool ok, const char *what )
{
    printf( "%s %s\n", ok ? "PASS" : "FAIL", what );
    fflush( stdout );
    if ( !ok )
        ++failures;
}

static void say( const QCString &line )
{
    printf( "%s\n", line.data() );
    fflush( stdout );
}

static QTime clock0;

TestObject::TestObject( DCOPClient *client )
    : QObject( 0, "testobject" ), DCOPObject( "obj" ), m_client( client ), m_trans( 0 )
{
}

bool TestObject::process( const QCString &fun, const QByteArray &data,
                          QCString &replyType, QByteArray &replyData )
{
    QDataStream args( data, IO_ReadOnly );
    QDataStream reply( replyData, IO_WriteOnly );
    if ( fun == "echo(QCString)" ) {
        QCString s;
        args >> s;
        echoTimes.append( clock0.elapsed() );
        replyType = "QCString";
        reply << s;
        return true;
    }
    if ( fun == "add(int,int)" ) {
        int a, b;
        args >> a >> b;
        replyType = "int";
        reply << a + b;
        return true;
    }
    if ( fun == "sender()" ) {
        replyType = "QCString";
        reply << m_client->senderId();
        return true;
    }
    if ( fun == "callback(QCString)" ) {
        // a call to the caller, which waits for this one's reply
        QCString s;
        args >> s;
        QByteArray d, rd;
        QCString rt;
        QDataStream ds( d, IO_WriteOnly );
        ds << s;
        QCString r;
        if ( m_client->call( m_client->senderId(), "obj", "echo(QCString)", d, rt, rd ) ) {
            QDataStream rs( rd, IO_ReadOnly );
            rs >> r;
        }
        replyType = "QCString";
        reply << r + "!";
        return true;
    }
    if ( fun == "delayed(int)" ) {
        int ms;
        args >> ms;
        m_trans = m_client->beginTransaction();
        m_delay = ms;
        QTimer::singleShot( ms, this, SLOT( finish() ) );
        replyType = "int";
        return true;
    }
    if ( fun == "emitSig(QCString)" ) {
        QCString s;
        args >> s;
        QByteArray d;
        QDataStream ds( d, IO_WriteOnly );
        ds << s;
        emitDCOPSignal( "sig(QCString)", d );
        replyType = "void";
        return true;
    }
    if ( fun == "slot(QCString)" ) {
        QCString s;
        args >> s;
        slotCalls.append( s );
        say( "SLOT " + s + " from " + m_client->senderId() );
        replyType = "void";
        return true;
    }
    if ( fun == "connectTo(QCString,bool)" ) {
        QCString sender;
        Q_INT8 vol;
        args >> sender >> vol;
        bool b = connectDCOPSignal( sender, "obj", "sig(QCString)", "slot(QCString)", vol != 0 );
        replyType = "bool";
        reply << (Q_INT8) b;
        return true;
    }
    if ( fun == "disconnectFrom(QCString)" ) {
        QCString sender;
        args >> sender;
        bool b = disconnectDCOPSignal( sender, "obj", "sig(QCString)", "slot(QCString)" );
        replyType = "bool";
        reply << (Q_INT8) b;
        return true;
    }
    if ( fun == "notify()" ) {
        m_client->setNotifications( true );
        connect( m_client, SIGNAL( applicationRegistered( const QCString & ) ),
                 this, SLOT( registered( const QCString & ) ) );
        connect( m_client, SIGNAL( applicationRemoved( const QCString & ) ),
                 this, SLOT( removed( const QCString & ) ) );
        replyType = "void";
        return true;
    }
    if ( fun == "daemon()" ) {
        m_client->setDaemonMode( true );
        replyType = "void";
        return true;
    }
    if ( fun == "quit()" ) {
        QTimer::singleShot( 0, qApp, SLOT( quit() ) );
        replyType = "void";
        return true;
    }
    return DCOPObject::process( fun, data, replyType, replyData );
}

QCStringList TestObject::functions()
{
    QCStringList l = DCOPObject::functions();
    l << "QCString echo(QCString)" << "int add(int,int)" << "QCString sender()"
      << "QCString callback(QCString)" << "int delayed(int)" << "void emitSig(QCString)"
      << "void slot(QCString)" << "bool connectTo(QCString,bool)" << "bool disconnectFrom(QCString)"
      << "void notify()" << "void daemon()" << "void quit()";
    return l;
}

void TestObject::finish()
{
    QCString rt = "int";
    QByteArray rd;
    QDataStream rs( rd, IO_WriteOnly );
    rs << m_delay;
    m_client->endTransaction( m_trans, rt, rd );
    m_trans = 0;
}

void TestObject::registered( const QCString &app )
{
    say( "REGISTERED " + app );
}

void TestObject::removed( const QCString &app )
{
    say( "REMOVED " + app );
}

void TestObject::asyncReply( int id, const QCString &type, const QByteArray &data )
{
    int v = -1;
    if ( type == "int" ) {
        QDataStream s( data, IO_ReadOnly );
        s >> v;
    }
    asyncReplies.append( QString( "%1:%2" ).arg( id ).arg( v ) );
}

// ---- the checks

static QCString callString( DCOPClient *c, const QCString &app, const QCString &fun, const QCString &arg,
                            bool *ok = 0 )
{
    QByteArray d, rd;
    QCString rt, r;
    QDataStream ds( d, IO_WriteOnly );
    ds << arg;
    bool b = c->call( app, "obj", fun, d, rt, rd );
    if ( b && rt == "QCString" ) {
        QDataStream rs( rd, IO_ReadOnly );
        rs >> r;
    }
    if ( ok )
        *ok = b;
    return r;
}

static int callInt( DCOPClient *c, const QCString &app, const QCString &fun, const QByteArray &d,
                    bool *ok, bool useEventLoop = false, int timeout = -1 )
{
    QByteArray rd;
    QCString rt;
    int v = -1;
    *ok = c->call( app, "obj", fun, d, rt, rd, useEventLoop, timeout );
    if ( *ok && rt == "int" ) {
        QDataStream rs( rd, IO_ReadOnly );
        rs >> v;
    }
    return v;
}

static void wait( int ms )
{
    QTime t;
    t.start();
    while ( t.elapsed() < ms )
        qApp->processEvents( 50 );
}

static int runChecks( DCOPClient *c, TestObject *obj, const QCString &srv )
{
    bool ok;

    // calls
    check( callString( c, srv, "echo(QCString)", "hello", &ok ) == "hello" && ok, "a call and its reply" );
    QByteArray d;
    {
        QDataStream ds( d, IO_WriteOnly );
        ds << 2 << 40;
    }
    check( callInt( c, srv, "add(int,int)", d, &ok ) == 42 && ok, "a call with arguments" );
    check( callString( c, srv, "sender()", "" ) == c->appId(), "the callee knows the caller (senderId)" );
    {
        QByteArray rd;
        QCString rt;
        check( !c->call( srv, "obj", "nosuch()", QByteArray(), rt, rd ), "an unknown function fails" );
        check( !c->call( "nosuchapp", "obj", "echo(QCString)", QByteArray(), rt, rd ),
               "a call to an application not there fails" );
        ok = c->call( srv, "DCOPClient", "objects()", QByteArray(), rt, rd );
        QCStringList objs;
        QDataStream rs( rd, IO_ReadOnly );
        rs >> objs;
        check( ok && objs.contains( "obj" ), "remote objects (DCOPClient objects())" );
    }

    // a call in a call: the server calls us back while we wait
    check( callString( c, srv, "callback(QCString)", "nested" ) == "nested!", "a call back during a call" );

    // a delayed reply (a transaction)
    {
        QByteArray dd;
        QDataStream ds( dd, IO_WriteOnly );
        ds << 300;
        QTime t;
        t.start();
        int v = callInt( c, srv, "delayed(int)", dd, &ok );
        check( ok && v == 300 && t.elapsed() >= 280, "a delayed reply (transaction)" );
    }

    // a timeout; the late reply is dropped
    {
        QByteArray dd;
        QDataStream ds( dd, IO_WriteOnly );
        ds << 1000;
        QTime t;
        t.start();
        callInt( c, srv, "delayed(int)", dd, &ok, false, 200 );
        check( !ok && t.elapsed() < 900, "a call times out" );
        wait( 1000 );
        check( callString( c, srv, "echo(QCString)", "after" ) == "after", "a call after a late reply" );
    }

    // the event loop: a call with useEventLoop, during which a timer runs
    {
        QByteArray dd;
        QDataStream ds( dd, IO_WriteOnly );
        ds << 600;
        int ticks = 0;
        QTimer timer;
        QObject::connect( &timer, SIGNAL( timeout() ), obj, SLOT( tick() ) );
        obj->ticks = 0;
        timer.start( 50 );
        int v = callInt( c, srv, "delayed(int)", dd, &ok, true );
        timer.stop();
        ticks = obj->ticks;
        check( ok && v == 600 && ticks >= 3, "a call in the event loop (useEventLoop)" );
    }

    // asynchronous calls
    {
        QByteArray dd;
        QDataStream ds( dd, IO_WriteOnly );
        ds << 200;
        obj->asyncReplies.clear();
        int id = c->callAsync( srv, "obj", "delayed(int)", dd, obj,
                               SLOT( asyncReply( int, const QCString &, const QByteArray & ) ) );
        check( id > 0, "callAsync returns an id" );
        wait( 600 );
        check( obj->asyncReplies.count() == 1 && obj->asyncReplies[0] == QString( "%1:200" ).arg( id ),
               "callAsync's reply reaches its slot" );
        int id2 = c->callAsync( "nosuchapp", "obj", "delayed(int)", dd, obj,
                                SLOT( asyncReply( int, const QCString &, const QByteArray & ) ) );
        check( id2 == 0, "callAsync to an application not there returns 0" );
    }

    // sends, also to many at once
    {
        say( "SENDING" );
        QByteArray dd;
        QDataStream ds( dd, IO_WriteOnly );
        ds << QCString( "sent" );
        check( c->send( srv, "obj", "slot(QCString)", dd ), "a send" );
        check( c->send( "dcopmulti*", "obj", "slot(QCString)", dd ), "a send to dcopmulti*" );
    }

    // the applications
    QCStringList apps = c->registeredApplications();
    check( apps.contains( srv ) && apps.contains( c->appId() ), "registeredApplications" );
    check( c->isApplicationRegistered( srv ) && !c->isApplicationRegistered( "nosuchapp" ),
           "isApplicationRegistered" );
    {
        QCString foundApp, foundObj;
        check( c->findObject( "dcopmulti*", "obj", "", QByteArray(), foundApp, foundObj )
               && foundApp.left( 9 ) == "dcopmulti" && foundObj == "obj", "findObject" );
    }

    // a unique name: the same name again gets -2
    {
        DCOPClient other;
        QCString id = other.registerAs( srv, false );
        check( id == srv + "-2", "a name taken: NAME-2" );
        QCString id2 = other.registerAs( "renamed", false );
        check( id2 == "renamed" && !c->isApplicationRegistered( srv + "-2" ),
               "a client renamed releases its old name" );
    }

    // signals
    {
        QByteArray dd;
        QDataStream ds( dd, IO_WriteOnly );
        ds << c->appId() << (Q_INT8) 0;
        QByteArray rd;
        QCString rt;
        ok = c->call( srv, "obj", "connectTo(QCString,bool)", dd, rt, rd );
        Q_INT8 b = 0;
        QDataStream rs( rd, IO_ReadOnly );
        rs >> b;
        check( ok && b, "the server connects to our signal" );
        say( "EMIT" );
        QByteArray sd;
        QDataStream ss( sd, IO_WriteOnly );
        ss << QCString( "signalled" );
        obj->emitDCOPSignal( "sig(QCString)", sd );
        // and our own connection to the server's signal
        check( obj->connectDCOPSignal( srv, "obj", "sig(QCString)", "slot(QCString)", false ),
               "a connection to the server's signal" );
        QByteArray md;
        QDataStream ms( md, IO_WriteOnly );
        ms << QCString( "back" );
        c->call( srv, "obj", "emitSig(QCString)", md, rt, rd );
        wait( 300 );
        check( obj->slotCalls.contains( "back" ), "the server's signal reaches our slot" );
        // a connection to a signal argument count that does not match
        check( !obj->connectDCOPSignal( srv, "obj", "sig(QCString)", "slot(int)", false ),
               "a slot with other arguments is refused" );
        check( !obj->connectDCOPSignal( "nosuchapp", "obj", "sig(QCString)", "slot(QCString)", true ),
               "a volatile connection to an application not there is refused" );
        obj->disconnectDCOPSignal( srv, "obj", "sig(QCString)", "slot(QCString)" );
        obj->slotCalls.clear();
        c->call( srv, "obj", "emitSig(QCString)", md, rt, rd );
        wait( 300 );
        check( obj->slotCalls.isEmpty(), "disconnected: the signal does not reach us" );
    }

    // calls from another chain wait while we wait for our reply
    {
        obj->echoTimes.clear();
        clock0.start();
        QByteArray dd;
        QDataStream ds( dd, IO_WriteOnly );
        ds << 800;
        // (dcop.sh starts "dcoptest echo" to call us at about 200 ms)
        say( "WAITING" );
        int v = callInt( c, srv, "delayed(int)", dd, &ok );
        int returned = clock0.elapsed();
        wait( 1500 );
        check( ok && v == 800, "the long call returns" );
        check( obj->echoTimes.count() == 1 && obj->echoTimes[0] >= returned - 20,
               "a call of another chain waits until our call returned" );
    }

    return failures;
}

void TestObject::tick()
{
    ++ticks;
}

int main( int argc, char **argv )
{
    if ( argc < 3 ) {
        fprintf( stderr, "usage: dcoptest server|kapp|check|echo NAME ...\n" );
        return 2;
    }
    QCString mode = argv[1];
    QCString name = argv[2];

    if ( mode == "kapp" ) {
        KAboutData about( "dcoptest", "dcoptest", "1.0" );
        int kargc = 1;
        KCmdLineArgs::init( kargc, argv, &about );
        KApplication app( false, false );
        app.dcopClient()->registerAs( name, false );
        TestObject obj( app.dcopClient() );
        QObject::connect( &app, SIGNAL( shutDown() ), &obj, SLOT( shutDown() ) );
        say( "READY " + app.dcopClient()->appId() );
        return app.exec();
    }

    QApplication app( argc, argv, false );
    DCOPClient *c = new DCOPClient;
    if ( mode == "echo" ) {
        c->attach();
        c->registerAs( "dcopecho" );
        QCString r = callString( c, name, "echo(QCString)", argc > 3 ? argv[3] : "" );
        say( "ECHO " + r );
        return 0;
    }
    QCString id = c->registerAs( name, false );
    TestObject obj( c );
    if ( mode == "server" ) {
        if ( argc > 3 && QCString( argv[3] ) == "--daemon" )
            c->setDaemonMode( true );
        say( "READY " + id );
        return app.exec();
    }
    if ( mode == "check" ) {
        say( "READY " + id );
        return runChecks( c, &obj, argc > 3 ? argv[3] : "dcoptestsrv" ) ? 1 : 0;
    }
    return 2;
}

#include "dcoptest.moc"
