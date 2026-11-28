/* vi: ts=8 sts=4 sw=4
 *
 * $Id: su.h 570635 2006-08-07 13:48:26Z jriddell $
 *
 * This file is part of the KDE project, module kdesu.
 * Copyright (C) 1999,2000 Geert Jansen <jansen@kde.org>
 *
 * This is free software; you can use this library under the GNU Library 
 * General Public License, version 2. See the file "COPYING.LIB" for the 
 * exact licensing terms.
 */

#ifndef __SU_h_Included__
#define __SU_h_Included__

#include <qcstring.h>

#include <kdelibs_export.h>

#include "stub.h"

/**
 * Executes a command under elevated privileges, using su.
 */

class KDESU_EXPORT SuProcess: public StubProcess
{
public:
    SuProcess(const QCString &user=0, const QCString &command=0);
    ~SuProcess();

    enum Errors { SuNotFound=1, SuNotAllowed, SuIncorrectPassword };

    /**
     * Executes the command. This will wait for the command to finish.
     */
    enum checkMode { NoCheck=0, Install=1, NeedPassword=2 } ;
    int exec(const char *password, int check=NoCheck);

    /** 
     * Checks if the stub is installed and the password is correct.
     * @return Zero if everything is correct, nonzero otherwise.
     */
    int checkInstall(const char *password);

    /**
     * Checks if a password is needed.
     */
    int checkNeedPassword();

    /**
     * The command that gives root privileges: "su" (root's password) or
     * "sudo" (the user's own password).  The entry super-user-command of
     * the group [super-user-command] of kdeglobals chooses it; without
     * one, it is sudo for the administrators (the members of the group
     * wheel, sudo or admin) when sudo is installed, else su (or sudo, if
     * kdelibs was built with KDE3_KDESU_SUDO_BACKEND).
     * @since 3.5.10
     */
    static QString superUserCommandName();

private:
    enum SuErrors { error=-1, ok=0, killme=1, notauthorized=2, notallowed=3 } ;
    int ConverseSU(const char *password);

protected:
    virtual void virtual_hook( int id, void* data );
private:
    class SuProcessPrivate;
    SuProcessPrivate *d;
    QString superUserCommand;
};

#endif
