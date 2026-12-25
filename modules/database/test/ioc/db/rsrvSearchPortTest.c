/*************************************************************************\
* Copyright (c) 2026 Brookhaven Science Associates, as Operator of
*     Brookhaven National Laboratory.
* SPDX-License-Identifier: EPICS
* EPICS BASE is distributed subject to a Software License Agreement found
* in file LICENSE that is included with this distribution.
\*************************************************************************/

/*
 * Check that RSRV receives name searches on the UDP port given by
 * EPICS_CAS_SEARCH_PORT while it listens for TCP connections on the
 * port given by EPICS_CAS_SERVER_PORT, and that its search replies
 * tell the client to use the TCP port.
 */

#include <stdlib.h>
#include <string.h>

#include "osiSock.h"
#include "envDefs.h"
#include "epicsStdio.h"
#include "caProto.h"
#include "dbAccess.h"
#include "iocInit.h"
#include "dbUnitTest.h"
#include "testMain.h"

void dbTestIoc_registerRecordDeviceDriver(struct dbBase *);

#define CLIENT_MINOR_VERSION 13u
#define SEARCH_CID 0x2a2a2a2au

static osiSockAddr loopback(unsigned short port)
{
    osiSockAddr addr;

    memset(&addr, 0, sizeof(addr));
    addr.ia.sin_family = AF_INET;
    addr.ia.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.ia.sin_port = htons(port);
    return addr;
}

/* Ask the OS for an unused port number above IPPORT_USERRESERVED */
static unsigned short freePort(int type, unsigned short avoid)
{
    int i;

    for (i = 0; i < 100; i++) {
        osiSockAddr addr = loopback(0);
        osiSocklen_t alen = sizeof(addr);
        unsigned short port = 0;
        SOCKET sock = epicsSocketCreate(AF_INET, type, 0);

        if (sock == INVALID_SOCKET)
            testAbort("Can't create socket");
        if (bind(sock, &addr.sa, sizeof(addr.ia)) == 0 &&
            getsockname(sock, &addr.sa, &alen) == 0)
            port = ntohs(addr.ia.sin_port);
        epicsSocketDestroy(sock);

        if (port > IPPORT_USERRESERVED && port != avoid)
            return port;
    }
    testAbort("Can't find a free port");
    return 0;
}

static void setPortEnv(const char *name, unsigned short port)
{
    char buf[8];

    epicsSnprintf(buf, sizeof(buf), "%u", port);
    epicsEnvSet(name, buf);
}

/* Send a CA name search for pvname to UDP port udpPort on the loopback
 * interface, up to maxTries times. Returns 1 and sets *pTcpPort to the
 * TCP port given in the server's reply, or returns 0 if no reply arrives.
 */
static int searchFor(unsigned short udpPort, const char *pvname,
    unsigned short *pTcpPort, int maxTries)
{
    union {
        caHdr hdr[2];
        char bytes[2 * sizeof(caHdr) + 64];
    } req;
    char reply[1024];
    size_t nameLen = strlen(pvname) + 1;
    size_t postSize = CA_MESSAGE_ALIGN(nameLen);
    size_t reqLen = 2 * sizeof(caHdr) + postSize;
    osiSockAddr dest = loopback(udpPort);
    SOCKET sock;
    int tries, found = 0;
#ifdef _WIN32
    DWORD timeout = 1000; /* ms */
#else
    struct timeval timeout;

    memset(&timeout, 0, sizeof(timeout));
    timeout.tv_sec = 1;
#endif

    if (postSize > sizeof(req.bytes) - 2 * sizeof(caHdr))
        testAbort("PV name '%s' too long", pvname);

    memset(&req, 0, sizeof(req));
    req.hdr[0].m_cmmd = htons(CA_PROTO_VERSION);
    req.hdr[0].m_count = htons(CLIENT_MINOR_VERSION);
    req.hdr[0].m_cid = htonl(1u); /* sequence number */
    req.hdr[1].m_cmmd = htons(CA_PROTO_SEARCH);
    req.hdr[1].m_postsize = htons((ca_uint16_t) postSize);
    req.hdr[1].m_dataType = htons(DOREPLY);
    req.hdr[1].m_count = htons(CLIENT_MINOR_VERSION);
    req.hdr[1].m_cid = htonl(SEARCH_CID);
    req.hdr[1].m_available = htonl(SEARCH_CID);
    memcpy(&req.bytes[2 * sizeof(caHdr)], pvname, nameLen);

    sock = epicsSocketCreate(AF_INET, SOCK_DGRAM, 0);
    if (sock == INVALID_SOCKET)
        testAbort("Can't create UDP socket");
    if (setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO,
            (void *) &timeout, sizeof(timeout)))
        testAbort("Can't set UDP socket timeout");

    for (tries = 0; tries < maxTries && !found; tries++) {
        int n;

        if (sendto(sock, req.bytes, (int) reqLen, 0,
                &dest.sa, sizeof(dest.ia)) != (int) reqLen) {
            testDiag("sendto port %u failed (%d)", udpPort, (int) SOCKERRNO);
            continue;
        }

        n = recvfrom(sock, reply, sizeof(reply), 0, NULL, NULL);
        if (n < 0) {
            /* timeout, or ICMP port unreachable from an earlier send */
            continue;
        }

        /* walk the messages in the reply datagram */
        {
            size_t pos = 0;

            while (pos + sizeof(caHdr) <= (size_t) n) {
                caHdr msg;

                memcpy(&msg, &reply[pos], sizeof(msg));
                if (ntohs(msg.m_cmmd) == CA_PROTO_SEARCH &&
                    ntohl(msg.m_available) == SEARCH_CID) {
                    *pTcpPort = ntohs(msg.m_dataType);
                    found = 1;
                    break;
                }
                pos += sizeof(caHdr) + ntohs(msg.m_postsize);
            }
        }
    }

    epicsSocketDestroy(sock);
    return found;
}

static int tcpConnects(unsigned short port)
{
    osiSockAddr dest = loopback(port);
    SOCKET sock = epicsSocketCreate(AF_INET, SOCK_STREAM, 0);
    int ok;

    if (sock == INVALID_SOCKET)
        testAbort("Can't create TCP socket");
    ok = connect(sock, &dest.sa, sizeof(dest.ia)) == 0;
    epicsSocketDestroy(sock);
    return ok;
}

MAIN(rsrvSearchPortTest)
{
    unsigned short tcpPort, udpPort, replyPort = 0;
    const char *rsrvPort;

    testPlan(5);

    if (!osiSockAttach())
        testAbort("osiSockAttach failed");

    tcpPort = freePort(SOCK_STREAM, 0);
    udpPort = freePort(SOCK_DGRAM, tcpPort);
    testDiag("Using TCP port %u and UDP search port %u", tcpPort, udpPort);

    /* Keep the server on the loopback interface */
    epicsEnvSet("EPICS_CAS_INTF_ADDR_LIST", "127.0.0.1");
    epicsEnvSet("EPICS_CAS_AUTO_BEACON_ADDR_LIST", "NO");
    epicsEnvSet("EPICS_CAS_BEACON_ADDR_LIST", "127.0.0.1");
    setPortEnv("EPICS_CAS_SERVER_PORT", tcpPort);
    setPortEnv("EPICS_CAS_SEARCH_PORT", udpPort);

    testdbPrepare();
    testdbReadDatabase("dbTestIoc.dbd", NULL, NULL);
    dbTestIoc_registerRecordDeviceDriver(pdbbase);
    testdbReadDatabase("xRecord.db", NULL, NULL);

    /* testIocInitOk() doesn't start servers, we need RSRV */
    if (iocInit())
        testAbort("iocInit failed");

    rsrvPort = getenv("RSRV_SERVER_PORT");
    testOk(rsrvPort && atoi(rsrvPort) == tcpPort,
        "RSRV_SERVER_PORT is %s (expected %u)",
        rsrvPort ? rsrvPort : "unset", tcpPort);

    testOk(tcpConnects(tcpPort),
        "TCP connection to EPICS_CAS_SERVER_PORT %u", tcpPort);

    testOk(searchFor(udpPort, "x", &replyPort, 5),
        "Search reply received on EPICS_CAS_SEARCH_PORT %u", udpPort);
    testOk(replyPort == tcpPort,
        "Search reply gives TCP port %u (expected %u)", replyPort, tcpPort);

    testOk(!searchFor(tcpPort, "x", &replyPort, 2),
        "No search reply on EPICS_CAS_SERVER_PORT %u", tcpPort);

    /* RSRV can only be paused, so its threads still use the database
     * and testdbCleanup() can't be called.
     */
    iocShutdown();
    osiSockRelease();

    return testDone();
}
