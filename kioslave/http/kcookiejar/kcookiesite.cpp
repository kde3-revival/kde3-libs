/*
    This file is part of the KDE libraries

    Copyright (c) 2026 The KDE 3 revival authors

    This library is free software; you can redistribute it and/or
    modify it under the terms of the GNU General Public License
    version 2 as published by the Free Software Foundation.

    This software is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
    General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this library; see the file COPYING. If not, write to
    the Free Software Foundation, Inc., 51 Franklin Street, Fifth Floor,
    Boston, MA 02110-1301, USA.
*/

#include <config.h>

#include "kcookiesite.h"

#include <qregexp.h>
#include <qstringlist.h>

#include <kurl.h>

#ifdef HAVE_LIBPSL
#include <libpsl.h>

static const psl_ctx_t *loadPsl()
{
    const psl_ctx_t *psl = psl_latest(NULL);
    if (!psl)
        psl = psl_builtin();
    return psl;
}
#endif

static QString normalizedHost(const QString &host)
{
    QString h = host.lower();
    while (h.endsWith("."))
        h.truncate(h.length() - 1);
    return h;
}

static bool isIPAddress(const QString &host)
{
    // IPv6 (with or without brackets) or all digits and dots (IPv4)
    return host.find(':') != -1 || host.startsWith("[") ||
           QRegExp("[0-9.]+").exactMatch(host);
}

QString KCookieSite::registrableDomain(const QString &host)
{
    QString h = normalizedHost(host);
    if (h.isEmpty() || isIPAddress(h))
        return h;

#ifdef HAVE_LIBPSL
    // initialised once, thread-safely (C++11 function-local static)
    static const psl_ctx_t *psl = loadPsl();
    if (psl)
    {
        QCString utf8 = h.utf8();
        const char *domain = psl_registrable_domain(psl, utf8.data());
        // NULL: the name is a public suffix itself ("co.uk", "github.io")
        // or a single label ("localhost")
        return domain ? QString::fromUtf8(domain) : h;
    }
#endif

    QStringList labels = QStringList::split('.', h);
    while (labels.count() > 2)
        labels.pop_front();
    return labels.join(".");
}

bool KCookieSite::sameSite(const QString &hostA, const QString &hostB)
{
    QString a = normalizedHost(hostA);
    QString b = normalizedHost(hostB);
    if (a == b)
        return true;
    if (a.isEmpty() || b.isEmpty() || isIPAddress(a) || isIPAddress(b))
        return false;
    return registrableDomain(a) == registrableDomain(b);
}

bool KCookieSite::isThirdParty(const QString &url, const QString &topLevelURL)
{
    if (topLevelURL.isEmpty())
        return false;
    if (topLevelURL == "true") // the old form of the meta data
        return true;
    return !sameSite(KURL(url).host(), KURL(topLevelURL).host());
}
