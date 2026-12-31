/*************************************************************************\
* Copyright (c) 2002 The University of Saskatchewan
* Copyright (c) 2008 UChicago Argonne LLC, as Operator of Argonne
*     National Laboratory.
* SPDX-License-Identifier: EPICS
* EPICS BASE is distributed subject to a Software License Agreement found
* in file LICENSE that is included with this distribution.
\*************************************************************************/
/*
 * Author: W. Eric Norum
 */
#define __BSD_VISIBLE 1
#include <sys/types.h>
#include <sys/socket.h>

#define EPICS_EXPOSE_LIBCOM_MONOTONIC_PRIVATE
#include <epicsStdio.h>
#include <epicsMutex.h>
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include "epicsSimpleNtp.h"
#include "epicsTime.h"
#include "osdTime.h"
#include "osiSNTPTime.h"
#include "osiClockTime.h"
#include "generalTimeSup.h"

#include <iocsh/initHooks.h>

#include <rtems.h>

extern "C" {

/* RTT statistics (stored in milliseconds) */
typedef struct {
    epicsMutexId lock;
    uint64_t totalQueries;
    uint64_t successCount;
    uint64_t failCount;
    uint64_t rttCount; /* Valid RTT samples (> 0) */
    double lastMs;
    double minMs;
    double maxMs;
    double meanMs;
    double m2; /* Sum of squares of differences from current mean (Welford's) */
} NtpRttStats;

extern rtems_interval rtemsTicksPerSecond;
static int ntpSocket = -1;
static const char* ntpIp;
static NtpRttStats ntpStats = {
    NULL, 0, 0, 0, 0, 0.0, 0.0, 0.0, 0.0, 0.0
};

static void recordNtpRtt(double rttMs, int status, int hasValidRtt)
{
    if (ntpStats.lock) {
        epicsMutexMustLock(ntpStats.lock);
    }

    ntpStats.totalQueries++;

    if (status == 0) {
        ntpStats.successCount++;

        if (hasValidRtt) {
            ntpStats.rttCount++;
            ntpStats.lastMs = rttMs;

            if (ntpStats.rttCount == 1) {
                ntpStats.minMs = rttMs;
                ntpStats.maxMs = rttMs;
                ntpStats.meanMs = rttMs;
                ntpStats.m2 = 0.0;
            } else {
                if (rttMs < ntpStats.minMs) {
                    ntpStats.minMs = rttMs;
                }
                if (rttMs > ntpStats.maxMs) {
                    ntpStats.maxMs = rttMs;
                }
                /* Welford's online algorithm for mean and variance */
                double delta = rttMs - ntpStats.meanMs;
                ntpStats.meanMs += delta / (double)ntpStats.rttCount;
                double delta2 = rttMs - ntpStats.meanMs;
                ntpStats.m2 += delta * delta2;
            }
        }
    } else {
        ntpStats.failCount++;
    }

    if (ntpStats.lock) {
        epicsMutexUnlock(ntpStats.lock);
    }
}

static void osdTimeRegister(void)
{
    /*
     * Check for EPICS_TS_NTP_INET first then RTEMS_NET_NTP_IP
     */
    ntpIp = getenv("EPICS_TS_NTP_INET");
    if (ntpIp == NULL) {
        ntpIp = getenv("RTEMS_NET_NTP_IP");
    }
    if (ntpIp != NULL) {
        SNTPTime_Init(100);
        ClockTime_Init(CLOCKTIME_SYNC);
    }
    osdMonotonicInit();
}

int osdSNTPGet(struct timespec *ts)
{
    uint64_t tStart = epicsMonotonicGet();
    int status = epicsSimpleNtpQuery(ntpSocket, ntpIp, ts);
    uint64_t tEnd = epicsMonotonicGet();

    if (status == 0 && tEnd > tStart) {
        /* epicsMonotonicGet() returns nanoseconds */
        double rttMs = (double)(tEnd - tStart) / 1.0e6;
        recordNtpRtt(rttMs, status, 1);
    } else {
        recordNtpRtt(0.0, status, 0);
    }

    return status;
}

void osdSNTPInit(void)
{
    if (!ntpStats.lock) {
        ntpStats.lock = epicsMutexCreate();
    }

    int r = epicsSimpleNtpOpen(&ntpSocket, 5);
    if (r < 0) {
        printf("osdSNTPInit() Can't create socket: %s\n", strerror (errno));
        return;
    }
}

void osdSNTPReport(void)
{
    printf("NTP Server = %s\n", ntpIp ? ntpIp : "(none)");

    NtpRttStats s;
    if (ntpStats.lock) {
        epicsMutexMustLock(ntpStats.lock);
        s = ntpStats;
        epicsMutexUnlock(ntpStats.lock);
    } else {
        s = ntpStats;
    }

    printf("  Queries: %llu total (%llu ok, %llu failed)\n",
           (unsigned long long)s.totalQueries,
           (unsigned long long)s.successCount,
           (unsigned long long)s.failCount);

    if (s.rttCount > 0) {
        double stdDevMs = 0.0;
        if (s.rttCount > 1) {
            stdDevMs = sqrt(s.m2 / (double)(s.rttCount - 1));
        }
        printf("  RTT (ms): last=%.3f, min=%.3f, max=%.3f, avg=%.3f, stddev=%.3f\n",
               s.lastMs, s.minMs, s.maxMs, s.meanMs, stdDevMs);
    } else {
        printf("  RTT (ms): last=n/a, min=n/a, max=n/a, avg=n/a, stddev=n/a\n");
    }
}

int osdTickGet(void)
{
    rtems_interval ticks;
#if __RTEMS_MAJOR__ < 5
    rtems_clock_get (RTEMS_CLOCK_GET_TICKS_SINCE_BOOT, &ticks);
#else
    ticks = rtems_clock_get_ticks_since_boot ();
#endif
    return ticks;

}

int osdTickRateGet(void)
{
    return rtemsTicksPerSecond;
}

/*
 * Use reentrant versions of time access
 */
int epicsTime_gmtime ( const time_t *pAnsiTime, struct tm *pTM )
{
    struct tm * pRet = gmtime_r ( pAnsiTime, pTM );
    if ( pRet ) {
        return epicsTimeOK;
    }
    else {
        return errno;
    }
}

int epicsTime_localtime ( const time_t *clock, struct tm *result )
{
    struct tm * pRet = localtime_r ( clock, result );
    if ( pRet ) {
        return epicsTimeOK;
    }
    else {
        return errno;
    }
}

rtems_interval rtemsTicksPerSecond;
double rtemsTicksPerSecond_double, rtemsTicksPerTwoSeconds_double;

} // extern "C"

/*
 * Static constructors are run too early in a standalone binary
 * to be able to initialize the SNTP time provider (the network
 * is not available yet), so wait until the start of building the
 * IOC.
 */
static void osdInitRegisterHook(initHookState state)
{
    switch (state) {
        case initHookAtIocBuild:
            osdTimeRegister();
            break;
        default:
            break;
    }
}

static int staticTimeRegister(void)
{
#if __RTEMS_MAJOR__ < 5
    rtems_clock_get (RTEMS_CLOCK_GET_TICKS_PER_SECOND, &rtemsTicksPerSecond);
#else
    rtemsTicksPerSecond = rtems_clock_get_ticks_per_second ();
#endif
    rtemsTicksPerSecond_double = rtemsTicksPerSecond;
    rtemsTicksPerTwoSeconds_double = rtemsTicksPerSecond_double * 2.0;
    return initHookRegister(osdInitRegisterHook);
}
static int done = staticTimeRegister();
