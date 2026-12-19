/*************************************************************************\
* SPDX-License-Identifier: EPICS
* EPICS BASE is distributed subject to a Software License Agreement found
* in file LICENSE that is included with this distribution.
\*************************************************************************/

/* callbackStop() runs what is queued before the workers exit. NQUEUED
 * requests wait behind the one worker, held inside a callback, when
 * callbackStop() is called; a helper thread lets the worker go only
 * after that, by a delay.
 */

#include "callback.h"
#include "epicsAtomic.h"
#include "epicsEvent.h"
#include "epicsThread.h"
#include "epicsUnitTest.h"
#include "testMain.h"

#define NQUEUED 50

static epicsEventId holdStarted, holdRelease;
static epicsCallback holdCb, queuedCb[NQUEUED];
static int nRun;

static void holdCallback(epicsCallback *pcb)
{
    epicsEventMustTrigger(holdStarted);
    epicsEventMustWait(holdRelease);
}

static void queuedCallback(epicsCallback *pcb)
{
    epicsAtomicIncrIntT(&nRun);
}

static void releaser(void *arg)
{
    epicsThreadSleep(0.5);
    epicsEventMustTrigger(holdRelease);
}

MAIN(callbackStopTest)
{
    epicsThreadOpts opts = EPICS_THREAD_OPTS_INIT;
    epicsThreadId tid;
    int i;

    testPlan(1);

    callbackInit();

    holdStarted = epicsEventMustCreate(epicsEventEmpty);
    holdRelease = epicsEventMustCreate(epicsEventEmpty);
    callbackSetCallback(holdCallback, &holdCb);
    callbackSetPriority(priorityLow, &holdCb);
    for (i = 0; i < NQUEUED; i++) {
        callbackSetCallback(queuedCallback, &queuedCb[i]);
        callbackSetPriority(priorityLow, &queuedCb[i]);
    }

    callbackRequest(&holdCb);
    epicsEventMustWait(holdStarted);
    for (i = 0; i < NQUEUED; i++)
        callbackRequest(&queuedCb[i]);

    opts.joinable = 1;
    tid = epicsThreadCreateOpt("releaser", releaser, NULL, &opts);
    callbackStop();
    testOk(epicsAtomicGetIntT(&nRun) == NQUEUED,
        "%d of %d callbacks queued at callbackStop() ran",
        epicsAtomicGetIntT(&nRun), NQUEUED);
    callbackCleanup();

    epicsThreadMustJoin(tid);
    epicsEventDestroy(holdStarted);
    epicsEventDestroy(holdRelease);

    return testDone();
}
