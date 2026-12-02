/*************************************************************************\
* Copyright (c) 2026 Fritz-Haber-Institut der Max-Planck-Gesellschaft
*
* SPDX-License-Identifier: EPICS
* EPICS BASE is distributed subject to a Software License Agreement found
* in file LICENSE that is included with this distribution.
\*************************************************************************/

/* epicsThreadPublishTest.c
 *
 * A thread must not be visible to anyone, including itself, before its
 * descriptor is complete.  On POSIX the creating thread only learns the
 * pthread_t from pthread_create(), which may return after the new thread
 * has started running.
 *
 * New threads are created at a higher priority than their creator, so
 * with real-time scheduling they usually run before pthread_create()
 * returns.  An observer thread walks the thread list continuously.
 * On a uniprocessor with SCHED_FIFO the higher priority children never
 * let the creator block, so the observer may not run at all.  The creator
 * therefore also walks the thread list once all threads of a batch have
 * started, before joining them (exited joinable threads stay on the
 * thread list until joined).
 *
 * Checks:
 *  - On entry, a new thread is on the thread list (epicsThreadGetId()).
 *  - On entry, epicsThreadGetPosixThreadId(self) equals pthread_self().
 *  - Every thread id seen by the observer or the creator equals the
 *    thread's own pthread_self().
 *
 * Run with TSan or helgrind to also check for data races.
 */

#include <stdio.h>
#include <string.h>

#include "epicsThread.h"
#include "epicsEvent.h"
#include "epicsMutex.h"
#include "epicsUnitTest.h"
#include "testMain.h"

/* posix/osdThread.h and Linux/osdThread.h provide epicsThreadGetPosixThreadId() */
#if (defined(osdThreadh) && !defined(_WIN32)) || defined(__linux__)
#  include <pthread.h>
#  define HAVE_POSIX_TID 1
#else
#  define HAVE_POSIX_TID 0
#endif

#define NROUNDS   100
#define NTHREADS  8
#define NSLOTS    (NROUNDS*NTHREADS)
#define PREFIX    "pub"

typedef struct {
    epicsThreadId id;       /* returned to the creator */
    int onList;             /* set by the thread itself */
    int tidOk;              /* set by the thread itself */
#if HAVE_POSIX_TID
    pthread_t self;         /* set by the thread itself */
    pthread_t observed;     /* set in observe() */
#endif
    int seen;               /* set in observe() */
} slot_t;

static slot_t slots[NSLOTS];
static epicsEventId stopObserver;
static epicsEventId batchStarted;   /* all threads of a batch have started */
static int nStarted;                /* protected by observeLock */
static epicsMutexId observeLock;    /* observe() runs in two threads */
static unsigned long observerWalks;
static int observerFirstRound = -1; /* creator round at first observer walk */
static int curRound;
static unsigned int childPrio;

static void child(void *arg)
{
    slot_t *s = arg;
    char name[16];
    epicsThreadId self = epicsThreadGetIdSelf();

    epicsThreadGetName(self, name, sizeof(name));
    s->onList = epicsThreadGetId(name) == self;
#if HAVE_POSIX_TID
    s->self = pthread_self();
    s->tidOk = pthread_equal(epicsThreadGetPosixThreadId(self), s->self);
#else
    s->tidOk = 1;
#endif
    /* uses tid on POSIX if real-time scheduled */
    epicsThreadSetPriority(self, epicsThreadGetPriority(self));

    epicsMutexMustLock(observeLock);
    if (++nStarted == NTHREADS)
        epicsEventMustTrigger(batchStarted);
    epicsMutexUnlock(observeLock);
}

static void observe(epicsThreadId id)
{
    char name[16];
    int idx;

    epicsThreadGetName(id, name, sizeof(name));
    if (strncmp(name, PREFIX, strlen(PREFIX)) != 0 ||
        sscanf(name + strlen(PREFIX), "%d", &idx) != 1 ||
        idx < 0 || idx >= NSLOTS)
        return;

    (void)epicsThreadGetPriority(id);
    (void)epicsThreadIsSuspended(id);
    epicsMutexMustLock(observeLock);
    if (!slots[idx].seen) {
#if HAVE_POSIX_TID
        slots[idx].observed = epicsThreadGetPosixThreadId(id);
#endif
        slots[idx].seen = 1;
    }
    epicsMutexUnlock(observeLock);
}

static void observer(void *arg)
{
    while (epicsEventTryWait(stopObserver) != epicsEventOK) {
        epicsThreadMap(observe);
        if (!observerWalks++) {
            epicsMutexMustLock(observeLock);
            observerFirstRound = curRound;
            epicsMutexUnlock(observeLock);
        }
    }
}

static void creator(void *arg)
{
    epicsThreadOpts opts = EPICS_THREAD_OPTS_INIT;
    unsigned int prio = epicsThreadGetPrioritySelf();
    int round, i;

    opts.joinable = 1;
    opts.stackSize = epicsThreadGetStackSize(epicsThreadStackSmall);
    if (epicsThreadHighestPriorityLevelBelow(epicsThreadPriorityMax, &opts.priority)
            != epicsThreadBooleanStatusSuccess || opts.priority <= prio)
        opts.priority = prio;
    childPrio = opts.priority;

    for (round = 0; round < NROUNDS; round++) {
        epicsMutexMustLock(observeLock);
        curRound = round;
        nStarted = 0;
        epicsMutexUnlock(observeLock);
        for (i = 0; i < NTHREADS; i++) {
            int idx = round*NTHREADS + i;
            char name[16];

            sprintf(name, PREFIX "%d", idx);
            slots[idx].id = epicsThreadCreateOpt(name, child, &slots[idx], &opts);
            if (!slots[idx].id)
                testAbort("epicsThreadCreateOpt(%s) failed", name);
        }
        epicsEventMustWait(batchStarted);
        epicsThreadMap(observe);    /* this batch is still on the list */
        for (i = 0; i < NTHREADS; i++)
            epicsThreadMustJoin(slots[round*NTHREADS + i].id);
    }
}

MAIN(epicsThreadPublishTest)
{
    epicsThreadOpts opts = EPICS_THREAD_OPTS_INIT;
    epicsThreadId tCreator, tObserver;
    int i, onList = 0, tidOk = 0, seen = 0, observedOk = 0;
    unsigned int prioObserver, prioCreator;
#if HAVE_POSIX_TID
    int posixObserver, posixCreator;
#endif

    testPlan(4);

    stopObserver = epicsEventMustCreate(epicsEventEmpty);
    observeLock = epicsMutexMustCreate();
    batchStarted = epicsEventMustCreate(epicsEventEmpty);
    opts.joinable = 1;
    opts.stackSize = epicsThreadGetStackSize(epicsThreadStackSmall);
    opts.priority = epicsThreadPriorityMedium;
    tObserver = epicsThreadCreateOpt("observer", observer, NULL, &opts);
    tCreator = epicsThreadCreateOpt("creator", creator, NULL, &opts);
    if (!tObserver || !tCreator)
        testAbort("Can't create test threads");

    prioObserver = epicsThreadGetPriority(tObserver);
    prioCreator = epicsThreadGetPriority(tCreator);
#if HAVE_POSIX_TID
    posixObserver = epicsThreadGetPosixPriority(tObserver);
    posixCreator = epicsThreadGetPosixPriority(tCreator);
#endif

    epicsThreadMustJoin(tCreator);
    testDiag("priorities: main %u, observer %u, creator %u, children %u",
             epicsThreadGetPrioritySelf(), prioObserver, prioCreator, childPrio);
#if HAVE_POSIX_TID
    testDiag("POSIX priorities: observer %d, creator %d",
             posixObserver, posixCreator);
#endif
    epicsEventMustTrigger(stopObserver);
    epicsThreadMustJoin(tObserver);
    epicsEventDestroy(stopObserver);
    epicsEventDestroy(batchStarted);
    epicsMutexDestroy(observeLock);

    for (i = 0; i < NSLOTS; i++) {
        onList += slots[i].onList;
        tidOk += slots[i].tidOk;
        if (slots[i].seen) {
            seen++;
#if HAVE_POSIX_TID
            observedOk += pthread_equal(slots[i].observed, slots[i].self) != 0;
#else
            observedOk++;
#endif
        }
    }

    testDiag("%d threads, %d seen on the thread list; observer thread walked it "
             "%lu times, first during round %d of %d",
             NSLOTS, seen, observerWalks, observerFirstRound, NROUNDS);
    testOk(onList == NSLOTS, "%d/%d threads on the thread list at entry",
           onList, NSLOTS);
#if HAVE_POSIX_TID
    testOk(tidOk == NSLOTS, "%d/%d threads see their own pthread_t at entry",
           tidOk, NSLOTS);
    testOk(observedOk == seen, "%d/%d observed thread ids are valid",
           observedOk, seen);
#else
    testSkip(2, "no POSIX thread id on this target");
#endif
    testOk(seen == NSLOTS, "%d/%d threads seen on the thread list", seen, NSLOTS);

    return testDone();
}
