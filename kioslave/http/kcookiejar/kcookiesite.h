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

#ifndef KCOOKIESITE_H
#define KCOOKIESITE_H

#include <qstring.h>

/*
 * "Same site" for cookies, shared by kio_http and the cookie jar.
 *
 * Two hosts are the same site when their registrable domains are
 * equal ("www.example.co.uk" and "shop.example.co.uk"; not
 * "a.github.io" and "b.github.io").  The registrable domain comes from
 * the Public Suffix List (libpsl: the system's list if it is newer than
 * the built-in one).  Without libpsl it is the last two labels of the
 * name, the heuristic kio_http used before.  IP addresses and names
 * that are a public suffix themselves are their own site.  The scheme
 * and the port do not matter.
 */
namespace KCookieSite
{
    /** The registrable domain of @p host, lower case, without a final dot. */
    QString registrableDomain(const QString &host);

    /** Whether @p hostA and @p hostB belong to the same site. */
    bool sameSite(const QString &hostA, const QString &hostB);

    /**
     * Whether a request for @p url is a third-party request in a page
     * whose top-level document is @p topLevelURL (the "cross-domain"
     * meta data KHTML sends).  An empty @p topLevelURL means "not
     * known" and is never third-party; "true" (the old form of the
     * meta data) always is.
     */
    bool isThirdParty(const QString &url, const QString &topLevelURL);
}

#endif
