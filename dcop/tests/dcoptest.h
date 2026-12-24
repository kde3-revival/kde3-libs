#ifndef DCOPTEST_H
#define DCOPTEST_H

#include <stdio.h>

#include <qobject.h>
#include <qstringlist.h>
#include <qvaluelist.h>

#include <dcopobject.h>

class DCOPClient;
class DCOPClientTransaction;

class TestObject : public QObject, public DCOPObject
{
    Q_OBJECT
public:
    TestObject( DCOPClient *client );
    bool process( const QCString &fun, const QByteArray &data,
                  QCString &replyType, QByteArray &replyData );
    QCStringList functions();

    QValueList<int> echoTimes;
    QStringList asyncReplies;
    QStringList slotCalls;
    int ticks;

public slots:
    void finish();
    void registered( const QCString &app );
    void removed( const QCString &app );
    void asyncReply( int id, const QCString &type, const QByteArray &data );
    void tick();
    void shutDown() { printf( "SHUTDOWN\n" ); fflush( stdout ); }

private:
    DCOPClient *m_client;
    DCOPClientTransaction *m_trans;
    int m_delay;
};

#endif
