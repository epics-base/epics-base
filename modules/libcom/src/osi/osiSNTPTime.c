/*************************************************************************\
* Copyright (c) 2008 UChicago Argonne LLC, as Operator of Argonne
*     National Laboratory.
* Copyright (c) 2002 The Regents of the University of California, as
*     Operator of Los Alamos National Laboratory.
* SPDX-License-Identifier: EPICS
* EPICS BASE is distributed subject to a Software License Agreement found
* in file LICENSE that is included with this distribution.
\*************************************************************************/

/* Original Author: Marty Kraimer
 * Date:  16JUN2000
 */

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <time.h>
#include <errno.h>

#include "epicsEvent.h"
#include "epicsExit.h"
#include "epicsTypes.h"
#include "cantProceed.h"
#include "epicsThread.h"
#include "epicsMutex.h"
#include "errlog.h"
#include "epicsGeneralTime.h"
#include "generalTimeSup.h"
#include "iocsh.h"
#include "osdTime.h"
#include "osiSNTPTime.h"
#include "taskwd.h"

#define NSEC_PER_SEC 1000000000
#define SNTPTimeSyncInterval 60.0
#define SNTPTimeSyncRetries 4


static struct {
    int             synchronize;
    int             synchronized;
    epicsEventId    loopEvent;
    int             syncsFailed;
    epicsMutexId    lock;
    epicsTimeStamp  syncTime;
    epicsUInt32     syncTick;
    epicsTimeStamp  clockTime;
    epicsUInt32     clockTick;
    epicsUInt32     ticksToSkip;
    double          tickRate;
} SNTPTimePvt;

static epicsThreadOnceId onceId = EPICS_THREAD_ONCE_INIT;


/* Forward references */

static int SNTPTimeGetCurrent(epicsTimeStamp *pDest);
static void SNTPTimeSync(void *dummy);


/* SNTPTime_Report iocsh command */
static const iocshArg ReportArg0 = { "interest_level", iocshArgArgv };
static const iocshArg * const ReportArgs[1] = { &ReportArg0 };
static const iocshFuncDef ReportFuncDef = {"SNTPTime_Report", 1, ReportArgs,
                                           "Display time provider synchronization state\n"
                                           "  interest_level - with level 1 it also shows:\n"
                                           "                    * synchronization interval\n"
                                           "                    * time when last synchronized\n"
                                           "                    * nominal and measured system tick rates\n"
                                           "                    * server address and RTT statistics\n"};
static void ReportCallFunc(const iocshArgBuf *args)
{
    int level = 0;
    if (args[0].aval.ac > 1 && args[0].aval.av[1] != NULL) {
        level = atoi(args[0].aval.av[1]);
    }
    SNTPTime_Report(level);
}

/* SNTPTime_Shutdown iocsh command */
static const iocshFuncDef ShutdownFuncDef = {"SNTPTime_Shutdown", 0, NULL,
                                             "Shuts down Simple NTP time synchronization thread\n"};
static void ShutdownCallFunc(const iocshArgBuf *args)
{
    SNTPTime_Shutdown(NULL);
}


/* Initialization */

static void SNTPTime_InitOnce(void *pprio)
{
    struct timespec timespecNow;

    SNTPTimePvt.synchronize    = 1;
    SNTPTimePvt.synchronized   = 0;
    SNTPTimePvt.loopEvent      = epicsEventMustCreate(epicsEventEmpty);
    SNTPTimePvt.syncsFailed    = 0;
    SNTPTimePvt.lock           = epicsMutexCreate();

    /* Initialize OS-dependent code */
    osdSNTPInit();

    /* Try to sync with NTP server */
    if (!osdSNTPGet(&timespecNow)) {
        SNTPTimePvt.syncTick = osdTickGet();
        if (timespecNow.tv_sec > POSIX_TIME_AT_EPICS_EPOCH && epicsTimeOK ==
                epicsTimeFromTimespec(&SNTPTimePvt.syncTime, &timespecNow)) {
            SNTPTimePvt.clockTick = SNTPTimePvt.syncTick;
            SNTPTimePvt.clockTime = SNTPTimePvt.syncTime;
            SNTPTimePvt.synchronized = 1;
        }
    }

    /* Start the sync thread */
    epicsThreadCreate("SNTPTimeSync", epicsThreadPriorityHigh,
        epicsThreadGetStackSize(epicsThreadStackSmall),
        SNTPTimeSync, NULL);

    epicsAtExit(SNTPTime_Shutdown, NULL);

    /* Register the iocsh commands */
    iocshRegister(&ReportFuncDef, ReportCallFunc);
    iocshRegister(&ShutdownFuncDef, ShutdownCallFunc);

    /* Finally register as a time provider */
    generalTimeRegisterCurrentProvider("SNTP", *(int *)pprio, SNTPTimeGetCurrent);
}

void SNTPTime_Init(int priority)
{
    epicsThreadOnce(&onceId, SNTPTime_InitOnce, &priority);
}


/* Shutdown */

void SNTPTime_Shutdown(void *dummy)
{
    SNTPTimePvt.synchronize = 0;
    epicsEventSignal(SNTPTimePvt.loopEvent);
}


/* Synchronization thread */

static void SNTPTimeSync(void *dummy)
{
    char lastSync[32] = "IOC was booted";

    taskwdInsert(0, NULL, NULL);

    for (epicsEventWaitWithTimeout(SNTPTimePvt.loopEvent, SNTPTimeSyncInterval);
         SNTPTimePvt.synchronize;
         epicsEventWaitWithTimeout(SNTPTimePvt.loopEvent, SNTPTimeSyncInterval)) {
        int             status;
        struct timespec timespecNow;
        epicsTimeStamp  timeNow;
        epicsUInt32     tickNow;
        double          diff;
        double          ntpDelta;

        status = osdSNTPGet(&timespecNow);
        tickNow = osdTickGet();

        if (status) {
            if (++SNTPTimePvt.syncsFailed > SNTPTimeSyncRetries &&
                SNTPTimePvt.synchronized) {
                errlogPrintf("SNTPTimeSync: NTP requests failed since %s - %s\n",
                    lastSync, strerror(errno));
                SNTPTimePvt.synchronized = 0;
            }
            continue;
        }

        if (timespecNow.tv_sec <= POSIX_TIME_AT_EPICS_EPOCH ||
            epicsTimeFromTimespec(&timeNow, &timespecNow) != epicsTimeOK) {
            errlogPrintf("SNTPTimeSync: Bad time received from NTP server\n");
            SNTPTimePvt.synchronized = 0;
            continue;
        }

        ntpDelta = epicsTimeDiffInSeconds(&timeNow, &SNTPTimePvt.syncTime);
        if (ntpDelta <= 0.0 && SNTPTimePvt.synchronized) {
            errlogPrintf("SNTPTimeSync: NTP time not increasing, delta = %g\n",
                ntpDelta);
            SNTPTimePvt.synchronized = 0;
            continue;
        }

        epicsTimeToStrftime(lastSync, sizeof(lastSync),
            "%Y-%m-%d %H:%M:%S.%06f", &SNTPTimePvt.syncTime);

        SNTPTimePvt.syncsFailed = 0;
        if (!SNTPTimePvt.synchronized) {
            errlogPrintf("SNTPTimeSync: Sync recovered at %s\n", lastSync);
        }

        epicsMutexMustLock(SNTPTimePvt.lock);
        diff = epicsTimeDiffInSeconds(&timeNow, &SNTPTimePvt.clockTime);
        if (diff >= 0.0) {
            SNTPTimePvt.ticksToSkip = 0;
        } else { /* don't go back in time */
            SNTPTimePvt.ticksToSkip = -diff * osdTickRateGet();
        }
        SNTPTimePvt.clockTick = tickNow;
        SNTPTimePvt.clockTime = timeNow;
        SNTPTimePvt.synchronized = 1;
        epicsMutexUnlock(SNTPTimePvt.lock);

        SNTPTimePvt.tickRate = (tickNow - SNTPTimePvt.syncTick) / ntpDelta;
        SNTPTimePvt.syncTick = tickNow;
        SNTPTimePvt.syncTime = timeNow;
    }

    SNTPTimePvt.synchronized = 0;
    taskwdRemove(0);
}


/* Time Provider Routine */

static int SNTPTimeGetCurrent(epicsTimeStamp *pDest)
{
    epicsUInt32 tickNow;
    epicsUInt32 ticksSince;

    if (!SNTPTimePvt.synchronized)
        return S_time_unsynchronized;

    epicsMutexMustLock(SNTPTimePvt.lock);

    tickNow = osdTickGet();
    ticksSince = tickNow - SNTPTimePvt.clockTick;

    if (SNTPTimePvt.ticksToSkip <= ticksSince) {
        if (SNTPTimePvt.ticksToSkip) {
            ticksSince -= SNTPTimePvt.ticksToSkip;
            SNTPTimePvt.ticksToSkip = 0;
        }

        if (ticksSince) {
            epicsUInt32 ticksPerSecond = osdTickRateGet();
            epicsUInt32 nsecsPerTick = NSEC_PER_SEC / ticksPerSecond;
            epicsUInt32 secsSince = ticksSince / ticksPerSecond;

            ticksSince -= secsSince * ticksPerSecond;
            SNTPTimePvt.clockTime.nsec += ticksSince * nsecsPerTick;
            if (SNTPTimePvt.clockTime.nsec >= NSEC_PER_SEC) {
                secsSince++;
                SNTPTimePvt.clockTime.nsec -= NSEC_PER_SEC;
            }
            SNTPTimePvt.clockTime.secPastEpoch += secsSince;
            SNTPTimePvt.clockTick = tickNow;
        }
    }

    *pDest = SNTPTimePvt.clockTime;

    epicsMutexUnlock(SNTPTimePvt.lock);
    return 0;
}


/* Status Report */

int SNTPTime_Report(int level)
{
    if (onceId == EPICS_THREAD_ONCE_INIT) {
        printf("SNTP driver not initialized\n");
    } else if (SNTPTimePvt.synchronize) {
        printf("SNTP driver %s synchronized with server\n",
            SNTPTimePvt.synchronized ? "is" : "is *not*");
        if (SNTPTimePvt.syncsFailed) {
            printf("Last successful sync was %.1f minutes ago\n",
                SNTPTimePvt.syncsFailed * SNTPTimeSyncInterval / 60.0);
        }
        if (level >= 1) {
            char lastSync[32];

            epicsTimeToStrftime(lastSync, sizeof(lastSync),
                "%Y-%m-%d %H:%M:%S.%06f", &SNTPTimePvt.syncTime);
            printf("Synchronization interval = %.1f seconds\n",
                SNTPTimeSyncInterval);
            printf("Last synchronized at %s\n",
                lastSync);
            printf("Current OS tick rate = %u Hz\n",
                osdTickRateGet());
            printf("Measured tick rate = %.3f Hz\n",
                SNTPTimePvt.tickRate);
            osdSNTPReport();
        }
    } else {
        printf("SNTP synchronization thread not running.\n");
    }
    return 0;
}
