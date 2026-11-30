/* vi: ts=8 sts=4 sw=4
*
* $Id: su.cpp 592751 2006-10-05 16:22:44Z coolo $
*
* This file is part of the KDE project, module kdesu.
* Copyright (C) 1999,2000 Geert Jansen <jansen@kde.org>
* 
* Sudo support added by Jonathan Riddell <jriddell@ ubuntu.com>
* Copyright (C) 2005 Canonical Ltd
*
* This is free software; you can use this library under the GNU Library 
* General Public License, version 2. See the file "COPYING.LIB" for the 
* exact licensing terms.
*
* su.cpp: Execute a program as another user with "class SuProcess".
*/

#include <config.h>

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <string.h>
#include <ctype.h>
#include <signal.h>

#include <sys/types.h>
#include <sys/stat.h>
#include <grp.h>
#include <limits.h>

#include <qglobal.h>
#include <qcstring.h>
#include <qfile.h>

#include <kconfig.h>
#include <kdebug.h>
#include <klocale.h>
#include <kstandarddirs.h>

#include "su.h"
#include "kcookie.h"


#ifndef __PATH_SU
#define __PATH_SU "false"
#endif

#define KDESU_SUDO_PROMPT "kdesu-sudo-password: "

#ifndef __PATH_SUDO
#define __PATH_SUDO "false"
#define KDESU_NO_PATH_SUDO
#endif

// Drops the terminal control sequences from what su or sudo writes to the
// pty: pam_systemd (systemd >= 258) announces the session it opens with an
// OSC 3008 sequence ("\033]3008;start=...;type=session\033\\"), between the
// password and kdesu_stub's greeting, and sudo opens a session for each run.
// A string sequence (OSC, DCS, ...) left open at the end of a piece goes on
// in the next one: escState is 0 outside, 1 inside one, 2 after an ESC in it.
static QCString stripControlSequences(const QCString &line, int &escState)
{
    QCString out;
    const uint len = line.length();
    uint i = 0;
    while (i < len) {
        const char c = line[i];
        if (escState == 2) {
            // an ESC in a string: ESC \ (ST) ends it
            escState = c == '\\' ? 0 : 1;
            i++;
        } else if (escState == 1) {
            if (c == '\a')
                escState = 0;
            else if (c == '\033')
                escState = 2;
            i++;
        } else if (c == '\033') {
            const char n = i + 1 < len ? line[i + 1] : '\0';
            i += 2;
            if (n == ']' || n == 'P' || n == '_' || n == '^' || n == 'X')
                escState = 1;
            else if (n == '[') {
                // CSI: parameters up to a final byte in 0x40-0x7e
                while (i < len && (line[i] < 0x40 || line[i] > 0x7e))
                    i++;
                i++;
            }
        } else {
            out += c;
            i++;
        }
    }
    return out;
}

SuProcess::SuProcess(const QCString &user, const QCString &command)
{
    m_User = user;
    m_Command = command;

    superUserCommand = superUserCommandName();
}

// Whether the user is an administrator: a member of the group wheel
// (Fedora, Arch), sudo (Debian) or admin (older Ubuntu), the groups that
// the sudoers files of the distributions let run anything as root.
static bool isAdministrator()
{
    static const char *const groups[] = { "wheel", "sudo", "admin" };
    gid_t admin[3];
    int nadmin = 0;
    for (int i = 0; i < 3; i++) {
        struct group *gr = getgrnam(groups[i]);
        if (gr)
            admin[nadmin++] = gr->gr_gid;
    }
    if (!nadmin)
        return false;

    // the primary groups too (kdesud runs setgid, so with another egid)
    long max = sysconf(_SC_NGROUPS_MAX);
    if (max < 0 || max > 65536)
        max = 65536;
    gid_t *list = new gid_t[max + 2];
    int m = getgroups(max, list);
    if (m < 0)
        m = 0;
    list[m++] = getgid();
    list[m++] = getegid();
    bool found = false;
    for (int i = 0; i < m && !found; i++)
        for (int j = 0; j < nadmin; j++)
            if (list[i] == admin[j])
                found = true;
    delete[] list;
    return found;
}

QString SuProcess::superUserCommandName()
{
    KConfig *config = KGlobal::config();
    KConfigGroupSaver saver(config, "super-user-command");
    const QString command = config->readEntry("super-user-command");
    if (command == "su" || command == "sudo")
        return command;
    if (!command.isEmpty())
        kdWarning() << "unknown super user command " << command << endl;

    if (QString::fromLatin1(DEFAULT_SUPER_USER_COMMAND) == "sudo")
        return "sudo";
    // (the build host may lack sudo: exec() also looks for it in $PATH)
#ifdef KDESU_NO_PATH_SUDO
    const bool haveSudo = !KStandardDirs::findExe("sudo").isEmpty();
#else
    const bool haveSudo = ::access(__PATH_SUDO, X_OK) == 0
                          || !KStandardDirs::findExe("sudo").isEmpty();
#endif
    if (haveSudo && isAdministrator())
        return "sudo";
    return "su";
}


SuProcess::~SuProcess()
{
}

int SuProcess::checkInstall(const char *password)
{
    return exec(password, Install);
}

int SuProcess::checkNeedPassword()
{
    return exec(0L, NeedPassword);
}

/*
* Execute a command with su(1).
*/

int SuProcess::exec(const char *password, int check)
{
    if (check)
        setTerminal(true);

    // since user may change after constructor (due to setUser())
    // we need to override sudo with su for non-root here
    if (m_User != "root") {
        superUserCommand = "su";
    }

    QCStringList args;
    if (superUserCommand == "sudo") {
        // a prompt of our own: sudo's own one varies, and its lecture on
        // the first use has lines that end with a colon too
        args += "-p";
        args += KDESU_SUDO_PROMPT;
        args += "-u";
    }

#ifdef Q_OS_DARWIN
    args += "-c";
    args += "staff";
#endif

    if ((m_Scheduler != SchedNormal) || (m_Priority > 50))
        args += "root";
    else
        args += m_User;
    
    if (superUserCommand == "su") {
        args += "-c";
    }
    args += QCString(__KDE_BINDIR) + "/kdesu_stub";
#ifndef Q_OS_DARWIN
    args += "-";
#endif

    ///    QCString command = __PATH_SU;
    ///    if (::access(__PATH_SU, X_OK) != 0)
    QCString command;
    if (superUserCommand == "sudo") {
#ifdef KDESU_NO_PATH_SUDO
        command = "";	// not found by the build: looked for in $PATH
#else
        command = __PATH_SUDO;
#endif
    } else {
        command = __PATH_SU;
    }
 
    if (::access(command, X_OK) != 0)
    {
      ///        command = QFile::encodeName(KGlobal::dirs()->findExe("su"));
        command = QFile::encodeName( KGlobal::dirs()->findExe(superUserCommand.ascii()) );
        if (command.isEmpty())
            return check ? SuNotFound : -1;
    }

    // kdDebug(900) << k_lineinfo << "Call StubProcess::exec()" << endl;
    if (StubProcess::exec(command, args) < 0)
    {
        return check ? SuNotFound : -1;
    }
    // kdDebug(900) << k_lineinfo << "Done StubProcess::exec()" << endl;

    SuErrors ret = (SuErrors) ConverseSU(password);
    // kdDebug(900) << k_lineinfo << "Conversation returned " << ret << endl;

    if (ret == error)
    {
        if (!check)
            kdError(900) << k_lineinfo << "Conversation with " << superUserCommand << " failed\n";
        return ret;
    }
    if (ret == notallowed)
    {
        kill(m_Pid, SIGKILL);
        return check ? SuNotAllowed : -1;
    }
    if (check == NeedPassword)
    {
        if (ret == killme)
        {
	  ///            if (kill(m_Pid, SIGKILL) < 0)
	  ///            {
	  ///                ret=error;
	  ///            }
            if ( superUserCommand == "sudo" ) {
 	        // sudo can not be killed, just return
 	        return ret;
 	    }
 	    if (kill(m_Pid, SIGKILL) < 0) {
 	        kdDebug() << k_funcinfo << "kill < 0" << endl;
 		//FIXME SIGKILL doesn't work for sudo,
 		//why is this different from su?
 		ret=error;
 	    }
            else
            {
                int iret = waitForChild();
                if (iret < 0) ret=error;
                else /* nothing */ {} ;
            }
        }
        return ret;
    }

    if (m_bErase && password) 
    {
        char *ptr = const_cast<char *>(password);
        const uint plen = strlen(password);
        for (unsigned i=0; i < plen; i++)
            ptr[i] = '\000';
    }

    if (ret == notauthorized)
    {
        kill(m_Pid, SIGKILL);
        if (superUserCommand != "sudo") {
            waitForChild();
        }
        return SuIncorrectPassword;
    }

    int iret = ConverseStub(check);
    if (iret < 0)
    {
        if (!check)
            kdError(900) << k_lineinfo << "Converstation with kdesu_stub failed\n";
        return iret;
    }
    else if (iret == 1)
    {
        kill(m_Pid, SIGKILL);
        waitForChild();
        return SuIncorrectPassword;
    }

    if (check == Install)
    {
        waitForChild();
        return 0;
    }

    iret = waitForChild();
    return iret;
}

/*
* Conversation with su: feed the password.
* Return values: -1 = error, 0 = ok, 1 = kill me, 2 not authorized,
* 3 not allowed (sudo: not in the sudoers file)
*/

int SuProcess::ConverseSU(const char *password)
{	
    enum { WaitForPrompt, CheckStar, HandleStub } state = WaitForPrompt;
    int colon;
    unsigned i, j;
    // kdDebug(900) << k_lineinfo << "ConverseSU starting." << endl;

    QCString line;
    QCString previous;	// the line before, for a prompt split in two reads
    int escState = 0;	// see stripControlSequences()
    while (true)
    {
        line = readLine();
        if (line.isNull())
            return ( state == HandleStub ? notauthorized : error);
        kdDebug(900) << k_lineinfo << "Read line <" << line << ">" << endl;
        // a piece that is only control sequences is no line of output
        // (an empty line is one: the newline after the password)
        if (!line.isEmpty())
        {
            line = stripControlSequences(line, escState);
            if (line.isEmpty())
                continue;
        }

        switch (state) 
        {
            //////////////////////////////////////////////////////////////////////////
            case WaitForPrompt:
            {
                // In case no password is needed.
                if (line == "kdesu_stub")
                {
                    unreadLine(line);
                    return ok;
                }
                // sudo without a password to ask (cached, NOPASSWD) may
                // refuse at once
                if (superUserCommand == "sudo"
                    && (line.contains("sudoers") || line.contains("not allowed")))
                    return notallowed;
    
                while(waitMS(m_Fd,100)>0)
                {
                    // There is more output available, so the previous line
                    // couldn't have been a password prompt (the definition
                    // of prompt being that  there's a line of output followed 
                    // by a colon, and then the process waits).
                    QCString more = readLine();
                    if (more.isEmpty())
                        break;
                    more = stripControlSequences(more, escState);
                    if (more.isEmpty())
                        continue;
                    if (superUserCommand == "sudo"
                        && (more.contains("sudoers") || more.contains("not allowed")))
                        return notallowed;
    
                    previous = line;
                    line = more;
                    kdDebug(900) << k_lineinfo << "Read line <" << more << ">" << endl;
                }
    
                // Match "Password: " with the regex ^[^:]+:[\w]*$.
                const uint len = line.length();
                for (i=0,j=0,colon=0; i<len; i++) 
                {
                    if (line[i] == ':') 
                    {
                        j = i; colon++;
                        continue;
                    }
                    if (!isspace(line[i]))
                        j++;
                }
                bool prompt = (colon == 1) && (line[j] == ':');
                if (superUserCommand == "sudo")
                {
                    // sudo's prompt is ours (-p), possibly in two pieces,
                    // unless PAM keeps its own; a line of sudo's lecture
                    // that ends with a colon is none
                    const QCString ours = QCString(KDESU_SUDO_PROMPT).stripWhiteSpace();
                    prompt = line.stripWhiteSpace() == ours
                        || (previous + line).stripWhiteSpace() == ours
                        || (prompt && (previous + line).lower().contains("password"));
                }
                previous = line;
                if (prompt)
                {
                    if (password == 0L)
                        return killme;
                    if (!checkPid(m_Pid))
                    {
                        kdError(900) << superUserCommand << " has exited while waiting for pwd." << endl;
                        return error;
                    }
                    if ((WaitSlave() == 0) && checkPid(m_Pid))
                    {
                        write(m_Fd, password, strlen(password));
                        write(m_Fd, "\n", 1);
                        state=CheckStar;
                    }
                    else
                    {
                        return error;
                    }
                }
                break;
            }
            //////////////////////////////////////////////////////////////////////////
            case CheckStar:
            {
                QCString s = line.stripWhiteSpace();
                if (s.isEmpty()) 
                {
                    state=HandleStub;
                    break;
                }
                const uint len = line.length();
                for (i=0; i< len; i++)
                    {
                if (s[i] != '*')
                    return error;
                }
                state=HandleStub;
                break;
            }
            //////////////////////////////////////////////////////////////////////////
            case HandleStub:
                // Read till we get "kdesu_stub"
                if (line == "kdesu_stub")
                {
                    unreadLine(line);
                    return ok;
 	        } else if (superUserCommand == "sudo") {
 	            // the sudoers file does not let the user ("... is not in
 	            // the sudoers file", "Sorry, user ... is not allowed to
 	            // execute ...")
 	            if (line.contains("sudoers") || line.contains("not allowed"))
 	                return notallowed;
 	            // sudo gives a "sorry" line so reaches here
 	            // with the wrong password
 	            return notauthorized;
                }
                break;
            //////////////////////////////////////////////////////////////////////////
        } // end switch
    } // end while (true)
    return ok;
}

void SuProcess::virtual_hook( int id, void* data )
{ StubProcess::virtual_hook( id, data ); }


