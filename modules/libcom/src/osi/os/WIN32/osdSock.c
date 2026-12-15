/*************************************************************************\
* Copyright (c) 2002 The University of Chicago, as Operator of Argonne
*     National Laboratory.
* Copyright (c) 2002 The Regents of the University of California, as
*     Operator of Los Alamos National Laboratory.
* SPDX-License-Identifier: EPICS
* EPICS Base is distributed subject to a Software License Agreement found
* in file LICENSE that is included with this distribution.
\*************************************************************************/

/*
 *      WIN32 specific initialization for bsd sockets,
 *      based on Chris Timossi's base/src/ca/windows_depend.c,
 *      and also further additions by Kay Kasemir when this was in
 *      dllmain.cc
 *
 *      7-1-97  -joh-
 *
 */

/*
 * ANSI C
 */
#include <stdio.h>
#include <stdlib.h>

/*
 * WIN32 specific
 */
#define VC_EXTRALEAN
#define STRICT
#include <winsock2.h>

#include "osiSock.h"
#include "errlog.h"
#include "epicsVersion.h"
#include "epicsThread.h"

/* Serialize the reference count with the first startup and last cleanup. */
static CRITICAL_SECTION socketLifecycleLock;
static unsigned nAttached = 0;
static WSADATA WsaData; /* version of winsock */

static void initSocketLifecycleLock ( void *unused )
{
    (void) unused;
    InitializeCriticalSection ( &socketLifecycleLock );
}

static void lockSocketLifecycle ( void )
{
    static epicsThreadOnceId once = EPICS_THREAD_ONCE_INIT;
    epicsThreadOnce ( &once, initSocketLifecycleLock, NULL );
    EnterCriticalSection ( &socketLifecycleLock );
}

LIBCOM_API unsigned epicsStdCall wsaMajorVersion ()
{
    unsigned version;
    lockSocketLifecycle ();
    version = (unsigned) LOBYTE( WsaData.wVersion );
    LeaveCriticalSection ( &socketLifecycleLock );
    return version;
}

/*
 * osiSockAttach()
 */
LIBCOM_API int epicsStdCall osiSockAttach()
{
    int status;

    lockSocketLifecycle ();
    if (nAttached) {
        nAttached++;
        LeaveCriticalSection ( &socketLifecycleLock );
        return TRUE;
    }

#if _DEBUG
    /* for gui applications, setup console for error messages */
    if (AllocConsole())
    {
        char title[256];
        DWORD titleLength = GetConsoleTitle(title, sizeof(title));
        if (titleLength) {
            titleLength = strlen (title);
            strncat (title, " " EPICS_VERSION_STRING, sizeof(title)-1);
        }
        else {
            strncpy(title, EPICS_VERSION_STRING, sizeof(title)-1);
        }
        title[sizeof(title)-1]= '\0';
        SetConsoleTitle(title);
        freopen( "CONOUT$", "a", stderr );
    }
#endif

    /*
     * attach to win sock
     */
    status = WSAStartup(MAKEWORD(/*major*/2,/*minor*/2), &WsaData);
    if (status != 0) {
        memset (&WsaData, '\0', sizeof(WsaData));
        LeaveCriticalSection ( &socketLifecycleLock );
        fprintf(stderr,
            "Unable to attach to windows sockets version 2. error=%d\n", status);
        fprintf(stderr,
            "A Windows Sockets II update for windows 95 is available at\n");
        fprintf(stderr,
            "http://www.microsoft.com/windows95/info/ws2.htm");
        return FALSE;
    }

#   if defined ( _DEBUG ) && 0
        fprintf(stderr, "EPICS attached to winsock version %s\n", WsaData.szDescription);
#   endif

    nAttached = 1u;
    LeaveCriticalSection ( &socketLifecycleLock );
    return TRUE;
}

/*
 * osiSockRelease()
 */
LIBCOM_API void epicsStdCall osiSockRelease()
{
    lockSocketLifecycle ();
    if (nAttached) {
        if (--nAttached==0u) {
            WSACleanup();
#           if defined ( _DEBUG ) && 0
                fprintf(stderr, "EPICS released winsock version %s\n", WsaData.szDescription);
#           endif
            memset (&WsaData, '\0', sizeof(WsaData));
        }
    }
    LeaveCriticalSection ( &socketLifecycleLock );
}

LIBCOM_API SOCKET epicsStdCall epicsSocketCreate (
    int domain, int type, int protocol )
{
    return socket ( domain, type, protocol );
}

LIBCOM_API SOCKET epicsStdCall epicsSocketAccept (
    SOCKET sock, struct sockaddr * pAddr, osiSocklen_t * addrlen )
{
    return accept ( sock, pAddr, addrlen );
}

LIBCOM_API void epicsStdCall epicsSocketDestroy ( SOCKET s )
{
    int status = closesocket ( s );
    if ( status < 0 ) {
        char buf [ 64 ];
        epicsSocketConvertErrnoToString (  buf, sizeof ( buf ) );
        errlogPrintf (
            "epicsSocketDestroy: failed to "
            "close a socket because \"%s\"\n", buf );
    }
}

/*
 * ipAddrToHostName
 */
LIBCOM_API unsigned epicsStdCall ipAddrToHostName
            (const struct in_addr *pAddr, char *pBuf, unsigned bufSize)
{
    struct hostent  *ent;

    if (bufSize<1) {
        return 0;
    }

    ent = gethostbyaddr((char *) pAddr, sizeof (*pAddr), AF_INET);
    if (ent) {
        strncpy (pBuf, ent->h_name, bufSize);
        pBuf[bufSize-1] = '\0';
        return strlen (pBuf);
    }
    return 0;
}

/*
 * hostToIPAddr ()
 */
LIBCOM_API int epicsStdCall hostToIPAddr
                (const char *pHostName, struct in_addr *pIPA)
{
    struct hostent *phe;

    phe = gethostbyname (pHostName);
    if (phe && phe->h_addr_list[0]) {
        if (phe->h_addrtype==AF_INET && phe->h_length<=sizeof(struct in_addr)) {
            struct in_addr *pInAddrIn = (struct in_addr *) phe->h_addr_list[0];

            *pIPA = *pInAddrIn;

            /*
             * success
             */
            return 0;
        }
    }

    /*
     * return indicating an error
     */
    return -1;
}


