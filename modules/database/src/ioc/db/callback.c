/*************************************************************************\
* Copyright (c) 2008 UChicago Argonne LLC, as Operator of Argonne
*     National Laboratory.
* Copyright (c) 2002 The Regents of the University of California, as
*     Operator of Los Alamos National Laboratory.
* Copyright (c) 2013 ITER Organization.
* SPDX-License-Identifier: EPICS
* EPICS BASE is distributed subject to a Software License Agreement found
* in file LICENSE that is included with this distribution.
\*************************************************************************/
/* callback.c */

/* general purpose callback tasks               */
/*
 *      Original Author:        Marty Kraimer
 *      Date:                   07-18-91
*/

#include <stddef.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#include "cantProceed.h"
#include "dbDefs.h"
#include <stdint.h>

#include "epicsAtomic.h"
#include "epicsEvent.h"
#include "epicsInterrupt.h"
#include "epicsString.h"
#include "epicsThread.h"
#include "epicsTimer.h"
#include "errlog.h"
#include "errMdef.h"
#include "taskwd.h"

#include "callback.h"
#include "dbAccessDefs.h"
#include "dbAddr.h"
#include "dbBase.h"
#include "dbCommon.h"
#include "dbFldTypes.h"
#include "dbLock.h"
#include "dbStaticLib.h"
#include "epicsExport.h"
#include "link.h"
#include "recSup.h"
#include "dbUnitTest.h" /* for testSyncCallback() */


static int callbackQueueSize = 2000;

/* Lock-free: requests push onto an inbox, workers pop one node at a
 * time from a shared ready stack. No path has an owner, so a stopped
 * thread holds back only its own callback. Three orderings make the
 * wakeups safe without one:
 * - trigger the sleeper's event first, claim its state word second;
 * - a worker sets busy before reading the queue, a request pushes
 *   before reading busy, so one of them sees the other and wakes a
 *   sleeper if every awake worker is busy;
 * - a worker woken CB_STALE_US ago that still has not run is stopped
 *   where it cannot migrate, so a requester stops counting on it and
 *   wakes another; a lone fresh wake-up gets a second beside it.
 */
#ifndef CB_FREE_EVERY
#define CB_FREE_EVERY 16   /* callbacks run between pool returns */
#endif
#ifndef CB_STALE_US
#define CB_STALE_US 20
#endif

/* worker state word: sleep epoch << 2 | state */
#define CB_AWAKE    0
#define CB_SLEEPING 1
#define CB_CLAIMED  2
#define CB_STATE(e, st) (((size_t)(e) << 2) | (st))
#define CB_ST(s)        ((s) & 3)
#define CB_EPOCH(s)     ((s) >> 2)
#define CB_MAX_WORKERS (8 * sizeof(size_t))

/* index of the lowest set bit of a non-zero mask; __builtin_ctzll
 * exists since gcc 3.4 */
#if (defined(__GNUC__) && __GNUC__ * 100 + __GNUC_MINOR__ >= 304) \
    || defined(__clang__)
#  define CB_LOWBIT(m) ((unsigned)__builtin_ctzll(m))
#else
static unsigned cbLowBit(size_t m)
{
    unsigned i = 0;
    while (!(m & 1)) { m >>= 1; i++; }
    return i;
}
#  define CB_LOWBIT(m) cbLowBit(m)
#endif

/* loads that need no fence of their own: each one below either feeds
 * a CAS that rejects a stale value, or follows a locked read-modify-
 * write or the busy mark's fence on the same thread, which already
 * orders it. epicsAtomicGet* puts a full fence before every load and
 * epicsAtomicSet* one after every store, each a store-buffer drain on
 * x86. The busy mark keeps its fence: the store must be visible before
 * the loads behind it. Clearing it only has to follow the callback. */
#if (defined(__GNUC__) && (__GNUC__ > 4 || (__GNUC__ == 4 && __GNUC_MINOR__ >= 7))) \
    || defined(__clang__)
#  define CB_GET_INT(p)  __atomic_load_n((p), __ATOMIC_RELAXED)
#  define CB_GET_SIZE(p) __atomic_load_n((p), __ATOMIC_RELAXED)
#  define CB_GET_PTR(p)  __atomic_load_n((p), __ATOMIC_RELAXED)
#  define CB_SET_INT_RELEASE(p, v) __atomic_store_n((p), (v), __ATOMIC_RELEASE)
#else
#  define CB_GET_INT(p)  epicsAtomicGetIntT(p)
#  define CB_GET_SIZE(p) epicsAtomicGetSizeT(p)
#  define CB_GET_PTR(p)  epicsAtomicGetPtrT(p)
#  define CB_SET_INT_RELEASE(p, v) epicsAtomicSetIntT((p), (v))
#endif

/* each worker, and each shared word of a queue, on its own pair of
 * cache lines: adjacent-line prefetch would otherwise drag a line the
 * other side writes per callback along with one this side only reads.
 * A false-sharing distance, not a correctness assumption: a longer
 * line only costs speed.  gcc 12+ knows the target's own distance. */
#if defined(__GCC_DESTRUCTIVE_SIZE) && __GCC_DESTRUCTIVE_SIZE > 128
#  define CB_WORKER_ALIGN __GCC_DESTRUCTIVE_SIZE
#else
#  define CB_WORKER_ALIGN 128
#endif
#if defined(_MSC_VER)
#  define CB_ALIGN_PRE  __declspec(align(CB_WORKER_ALIGN))
#  define CB_ALIGN_POST
#elif defined(__GNUC__)
#  define CB_ALIGN_PRE
#  define CB_ALIGN_POST __attribute__((aligned(CB_WORKER_ALIGN)))
#else
#  define CB_ALIGN_PRE
#  define CB_ALIGN_POST
#endif

typedef struct cbNode {
    epicsCallback *cb;
    struct cbNode *next;
} cbNode;

/* free list and ready stack heads: node index in the low bits, ABA tag
 * above, packed in one size_t. callbackInit() gives the index the bits
 * the queue size needs and the tag the rest, at least CB_TAG_MIN_BITS,
 * so the tag wraps only after 2^tagBits pops during one stalled CAS.
 * CB_NEXT_HEAD is head h with the tag incremented and index i: setting
 * the index bits and adding 1 carries into the tag. */
#define CB_TAG_MIN_BITS 16
#define CB_MAX_QUEUE  (((size_t)1 << (8 * sizeof(size_t) - CB_TAG_MIN_BITS)) - 1)
#define CB_IDX_NONE(q)        ((q)->idxMask)
#define CB_IDX(q, h)          ((h) & (q)->idxMask)
#define CB_NEXT_HEAD(q, h, i) ((((h) | (q)->idxMask) + 1) | (size_t)(i))

typedef CB_ALIGN_PRE struct cbWorker {
    epicsEventId wake;
    size_t state;               /* atomic CB_STATE; AWAKE -> SLEEPING and
                                 * * -> AWAKE by the worker, SLEEPING ->
                                 * CLAIMED by a waker */
    int busy;                   /* atomic: inside a callback */
    size_t claimedAt;           /* atomic: when (us) the claim was made,
                                 * 0 if made in interrupt context and not
                                 * yet seen by a thread */
    EpicsAtomicPtrT done;       /* cbNode*: nodes handed to callbacks, not
                                 * yet back in the pool; the worker adds
                                 * one and takes all, a requester that
                                 * finds the pool empty takes all */
    epicsThreadId tid;
    unsigned idx;
} CB_ALIGN_POST cbWorker;

/* the shared words on their own cache-line pairs, grouped by who
 * writes them: the inbox and the free list by requesters, the counters
 * by both, the ready stack by workers per take */
typedef CB_ALIGN_PRE struct cbQueueSet {
    EpicsAtomicPtrT inbox;  /* cbNode*, newest first */
    char pad0[CB_WORKER_ALIGN - sizeof(EpicsAtomicPtrT)];
    size_t freeHead;        /* atomic, index | tag << index bits */
    char pad1[CB_WORKER_ALIGN - sizeof(size_t)];
    int nQueued;            /* atomic: nodes taken but not yet run */
    int maxQueued;          /* atomic, racy high-water mark */
    int queueOverflows;
    char pad2[CB_WORKER_ALIGN - 3 * sizeof(int)];
    size_t ready;           /* atomic, packed like freeHead: nodes taken
                             * from the inbox, oldest first */
    char pad3[CB_WORKER_ALIGN - sizeof(size_t)];
    size_t sleepers;        /* atomic bitmask hint: SLEEPING workers nobody
                             * has taken yet; set by the worker, cleared by
                             * its taker or the worker */
    int nAwake;             /* atomic: workers not SLEEPING (incl. CLAIMED);
                             * lags the claim CAS, so it can read below 0 */
    char pad4[CB_WORKER_ALIGN - sizeof(size_t) - sizeof(int)];
    cbNode *pool;
    size_t idxMask;         /* index bits of a packed head, all ones */
    int shutdown; // use atomic
    int queueOverflow;      /* atomic: full was reported, no node returned since */
    int threadsConfigured;
    int threadsRunning;
    cbWorker *workers;
    void *workersRaw;       /* allocation behind the aligned workers array */
} CB_ALIGN_POST cbQueueSet;

static cbQueueSet callbackQueue[NUM_CALLBACK_PRIORITIES];

int callbackThreadsDefault = 1;
/* Don't know what a reasonable default is (yet).
 * For the time being: parallel means 2 if not explicitly specified */
int callbackParallelThreadsDefault = 2;
epicsExportAddress(int,callbackParallelThreadsDefault);

/* Timer for Delayed Requests */
static epicsTimerQueueId timerQueue;

enum cbState_t {
    cbInit,  /* before callbackInit() and after callbackCleanup() */
    cbRun,   /* after callbackInit() and before callbackStop() */
    cbStop,  /* after callbackStop() and before callbackCleanup() */
};

static int cbState; // holdscbState_t, use atomic ops

static epicsEventId startStopEvent;

/* Static data */
static const char *threadNamePrefix[NUM_CALLBACK_PRIORITIES] = {
    "cbLow", "cbMedium", "cbHigh"
};
#define FULL_MSG(name) "callbackRequest: " ERL_ERROR " " name " ring buffer full\n"
static const char *fullMessage[NUM_CALLBACK_PRIORITIES] = {
    FULL_MSG("cbLow"), FULL_MSG("cbMedium"), FULL_MSG("cbHigh")
};
static const unsigned int threadPriority[NUM_CALLBACK_PRIORITIES] = {
    epicsThreadPriorityScanLow - 1,
    epicsThreadPriorityScanLow + 4,
    epicsThreadPriorityScanHigh + 1
};


int callbackSetQueueSize(int size)
{
    if (size<=0) {
        fprintf(stderr, "Queue size must be positive\n");
        return -1;
    }
    if ((size_t)size > CB_MAX_QUEUE) {
        fprintf(stderr, "Queue size must be at most %lu\n",
            (unsigned long)CB_MAX_QUEUE);
        return -1;
    }
    if (epicsAtomicGetIntT(&cbState)!=cbInit) {
        fprintf(stderr, "Callback system already initialized\n");
        return -1;
    }
    callbackQueueSize = size;
    return 0;
}

int callbackQueueStatus(const int reset, callbackQueueStats *result)
{
    int ret;
    if (epicsAtomicGetIntT(&cbState)==cbInit) return -1;
    if (result) {
        int prio;
        result->size = callbackQueueSize;
        for(prio = 0; prio < NUM_CALLBACK_PRIORITIES; prio++) {
            cbQueueSet *mySet = &callbackQueue[prio];
            result->numUsed[prio] = epicsAtomicGetIntT(&mySet->nQueued);
            result->maxUsed[prio] = epicsAtomicGetIntT(&mySet->maxQueued);
            result->numOverflow[prio] = epicsAtomicGetIntT(&mySet->queueOverflows);
        }
        ret = 0;
    } else {
        ret = -2;
    }
    if (reset) {
        int prio;
        for(prio = 0; prio < NUM_CALLBACK_PRIORITIES; prio++) {
            epicsAtomicSetIntT(&callbackQueue[prio].maxQueued, 0);
        }
    }
    return ret;
}

void callbackQueueShow(const int reset)
{
    callbackQueueStats stats;
    if (callbackQueueStatus(reset, &stats) == -1) {
        fprintf(stderr, "Callback system not initialized, yet. Please run "
            "iocInit before using this command.\n");
    } else {
        int prio;
        printf("PRIORITY  HIGH-WATER MARK      IN USE  Q SIZE  %% USED  Q OVERFLOWS\n");
        for (prio = 0; prio < NUM_CALLBACK_PRIORITIES; prio++) {
            double qusage = 100.0 * stats.numUsed[prio] / stats.size;
            printf("%8s  %15d  %10d  %6d  %6.1f  %11d\n",
                   threadNamePrefix[prio], stats.maxUsed[prio],
                   stats.numUsed[prio], stats.size, qusage,
                   stats.numOverflow[prio]);
        }
    }
}

int callbackParallelThreads(int count, const char *prio)
{
    if (epicsAtomicGetIntT(&cbState)!=cbInit) {
        fprintf(stderr, "Callback system already initialized\n");
        return -1;
    }

    if (count < 0)
        count = epicsThreadGetCPUs() + count;
    else if (count == 0)
        count = callbackParallelThreadsDefault;
    if (count < 1) count = 1;
    if (count > (int)CB_MAX_WORKERS) {
        fprintf(stderr, "callbackParallelThreads: %d threads requested, "
            "using the limit of %d\n", count, (int)CB_MAX_WORKERS);
        count = CB_MAX_WORKERS;
    }

    if (!prio || *prio == 0 || strcmp(prio, "*") == 0) {
        int i;

        for (i = 0; i < NUM_CALLBACK_PRIORITIES; i++) {
            callbackQueue[i].threadsConfigured = count;
        }
    }
    else {
        dbMenu *pdbMenu;
        int i;

        if (!pdbbase) {
            fprintf(stderr, "callbackParallelThreads: pdbbase not set\n");
            return -1;
        }

        /* Find prio in menuPriority */
        pdbMenu = dbFindMenu(pdbbase, "menuPriority");
        if (!pdbMenu) {
            fprintf(stderr, "callbackParallelThreads: No Priority menu\n");
            return -1;
        }

        for (i = 0; i < pdbMenu->nChoice; i++) {
            if (epicsStrCaseCmp(prio, pdbMenu->papChoiceValue[i]) == 0)
                goto found;
        }
        fprintf(stderr, "callbackParallelThreads: "
            "Unknown priority \"%s\"\n", prio);
        return -1;

found:
        callbackQueue[i].threadsConfigured = count;
    }
    return 0;
}

/* node pool: tagged lock-free LIFO; pop is per node, push is a chain */
static cbNode *nodeAlloc(cbQueueSet *mySet)
{
    for (;;) {
        size_t h = CB_GET_SIZE(&mySet->freeHead);
        size_t i = CB_IDX(mySet, h);
        cbNode *n;
        size_t nx;
        if (i == CB_IDX_NONE(mySet)) return NULL;
        n = &mySet->pool[i];
        nx = n->next ? (size_t)(n->next - mySet->pool) : CB_IDX_NONE(mySet);
        if (epicsAtomicCmpAndSwapSizeT(&mySet->freeHead, h,
                CB_NEXT_HEAD(mySet, h, nx)) == h)
            return n;
    }
}

static void nodeFreeChain(cbQueueSet *mySet, cbNode *first, cbNode *last)
{
    for (;;) {
        size_t h = CB_GET_SIZE(&mySet->freeHead);
        size_t i = CB_IDX(mySet, h);
        last->next = (i == CB_IDX_NONE(mySet)) ? NULL : &mySet->pool[i];
        if (epicsAtomicCmpAndSwapSizeT(&mySet->freeHead, h,
                CB_NEXT_HEAD(mySet, h, first - mySet->pool)) == h)
            return;
    }
}

/* a worker returns the n nodes it has run, which re-arms the full
 * message. Counted out first: a requester that takes one of them
 * counts it in again. */
static void nodesRan(cbQueueSet *mySet, cbNode *first, cbNode *last, int n)
{
    epicsAtomicAddIntT(&mySet->nQueued, -n);
    nodeFreeChain(mySet, first, last);
    if (CB_GET_INT(&mySet->queueOverflow))
        epicsAtomicSetIntT(&mySet->queueOverflow, 0);
}

/* the pool is empty: take the nodes a worker has not returned yet,
 * keep one and return the rest. A worker inside a callback that blocks
 * would otherwise hold them. */
static cbNode *nodeReclaim(cbQueueSet *mySet)
{
    int j;

    for (j = 0; j < mySet->threadsConfigured; j++) {
        cbWorker *w = &mySet->workers[j];
        cbNode *first = CB_GET_PTR(&w->done), *last;
        int n = 1;

        if (!first ||
            epicsAtomicCmpAndSwapPtrT(&w->done, first, NULL) != first)
            continue;
        for (last = first; last->next; last = last->next) n++;
        epicsAtomicAddIntT(&mySet->nQueued, -n);
        if (n > 1)
            nodeFreeChain(mySet, first->next, last);
        return first;
    }
    return NULL;
}

/* ready stack: the same tagged LIFO; a take is one node from the
 * head, a push is a chain */
static void readyPush(cbQueueSet *mySet, cbNode *first, cbNode *last, size_t *ph)
{
    size_t h = *ph;
    for (;;) {
        size_t i = CB_IDX(mySet, h), cur, nh;
        last->next = (i == CB_IDX_NONE(mySet)) ? NULL : &mySet->pool[i];
        nh = CB_NEXT_HEAD(mySet, h, first - mySet->pool);
        cur = epicsAtomicCmpAndSwapSizeT(&mySet->ready, h, nh);
        if (cur == h) { *ph = nh; return; }
        h = cur;
    }
}

/* take the head node of the ready stack with one CAS; *more says
 * whether the stack holds more. *ph is the head as this worker last
 * left it: a CAS against it needs no fresh read while nobody else
 * touched the stack, and returns the current head when somebody did.
 * Reading the node's next races with other takers, but every next
 * pointer leads into the pool or to NULL and the tagged head rejects
 * a node that changed under us. */
static cbNode *readyTake(cbQueueSet *mySet, size_t *ph, int *more)
{
    size_t h = *ph;
    if (CB_IDX(mySet, h) == CB_IDX_NONE(mySet))
        h = CB_GET_SIZE(&mySet->ready);
    for (;;) {
        size_t i = CB_IDX(mySet, h), nx, cur, nh;
        cbNode *n;
        if (i == CB_IDX_NONE(mySet)) { *ph = h; *more = 0; return NULL; }
        n = &mySet->pool[i];
        nx = n->next ? (size_t)(n->next - mySet->pool) : CB_IDX_NONE(mySet);
        nh = CB_NEXT_HEAD(mySet, h, nx);
        cur = epicsAtomicCmpAndSwapSizeT(&mySet->ready, h, nh);
        if (cur == h) {
            n->next = NULL;
            *ph = nh;
            *more = nx != CB_IDX_NONE(mySet);
            return n;
        }
        h = cur;
    }
}

static int readyEmpty(cbQueueSet *mySet)
{
    return CB_IDX(mySet, CB_GET_SIZE(&mySet->ready)) == CB_IDX_NONE(mySet);
}

/* take the whole inbox and reverse it to oldest first; *plast is its
 * last node */
static cbNode *grabInbox(cbQueueSet *mySet, cbNode **plast)
{
    cbNode *head, *rev = NULL;

    do {
        head = CB_GET_PTR(&mySet->inbox);
        if (!head) return NULL;
    } while (epicsAtomicCmpAndSwapPtrT(&mySet->inbox, head, NULL) != head);
    *plast = head;
    while (head) {
        cbNode *nx = head->next;
        head->next = rev;
        rev = head;
        head = nx;
    }
    return rev;
}

/* the next node to run: from the ready stack, else the oldest of the
 * inbox, whose rest goes onto the stack. *more says whether the stack
 * holds work after this */
static cbNode *nextNode(cbQueueSet *mySet, size_t *ph, int *more)
{
    cbNode *nd = readyTake(mySet, ph, more), *last;

    if (nd) return nd;
    nd = grabInbox(mySet, &last);
    if (!nd) return NULL;   /* *more is 0 from the take */
    *more = nd->next != NULL;
    if (nd->next) {
        readyPush(mySet, nd->next, last, ph);
        nd->next = NULL;
    }
    return nd;
}

/* clear worker i's hint bit; returns whether this call cleared it */
static int takeSleeperBit(cbQueueSet *mySet, unsigned i)
{
    size_t bit = (size_t)1 << i;
    for (;;) {
        size_t m = CB_GET_SIZE(&mySet->sleepers);
        if (!(m & bit)) return 0;
        if (epicsAtomicCmpAndSwapSizeT(&mySet->sleepers, m, m & ~bit) == m) return 1;
    }
}

/* trigger a sleeping worker, then claim it (SLEEPING -> CLAIMED of the
 * same epoch) so it is counted awake. A failed claim means the worker
 * left that sleep by itself and counted itself; the trigger then at
 * worst wakes its next sleep once for nothing. */
static void triggerAndClaim(cbQueueSet *mySet, cbWorker *w, size_t s)
{
    epicsAtomicSetSizeT(&w->claimedAt, epicsInterruptIsInterruptContext() ? 0 :
        ((size_t)(epicsMonotonicGet() >> 10) | 1));
    epicsEventSignal(w->wake);
    if (epicsAtomicCmpAndSwapSizeT(&w->state, s, CB_STATE(CB_EPOCH(s), CB_CLAIMED)) != s)
        return;
    epicsAtomicIncrIntT(&mySet->nAwake);
}

/* wake one sleeping worker. One trigger is enough even when the claim
 * fails: the worker then left its sleep by itself after the request
 * was pushed and reads the queue next. (A retry would never end on
 * one core where the worker preempts the trigger, runs, and sleeps
 * again before the claim.) Tries the hinted workers first, then every
 * worker once if nAwake says one sleeps: a waker stopped after taking
 * a bit leaves none. A worker found in neither pass is leaving its
 * sleep and reads the queue. */
static void pokeSleeper(cbQueueSet *mySet)
{
    size_t m = CB_GET_SIZE(&mySet->sleepers);
    int i;

    while (m) {
        i = CB_LOWBIT(m);
        m &= ~((size_t)1 << i);
        if (!takeSleeperBit(mySet, i)) continue;
        {
            cbWorker *w = &mySet->workers[i];
            size_t s = CB_GET_SIZE(&w->state);
            if (CB_ST(s) == CB_SLEEPING) {
                triggerAndClaim(mySet, w, s);
                return;
            }
        }
        /* its bit was stale: that worker is leaving its sleep; scan again */
        m = CB_GET_SIZE(&mySet->sleepers);
    }
    if (CB_GET_INT(&mySet->nAwake) < mySet->threadsConfigured) {
        for (i = 0; i < mySet->threadsConfigured; i++) {
            cbWorker *w = &mySet->workers[i];
            size_t s = CB_GET_SIZE(&w->state);
            if (CB_ST(s) == CB_SLEEPING) {
                triggerAndClaim(mySet, w, s);
                return;
            }
        }
    }
}

/* whether some worker will read the inbox before its next callback or
 * sleep: one running outside a callback, or two woken less than
 * CB_STALE_US ago. One woken worker alone is not enough: it may be
 * stopped with no later request to notice. Ageing reads the clock,
 * floating point on vxWorks, so an interrupt context counts every
 * woken worker and leaves the age to the next request made from a
 * thread. */
static int anyReady(cbQueueSet *mySet)
{
    int j;
    size_t now = 0;
    int fresh = 0;

    for (j = 0; j < mySet->threadsConfigured; j++) {
        cbWorker *w = &mySet->workers[j];
        unsigned st = CB_ST(CB_GET_SIZE(&w->state));

        if (st == CB_AWAKE) {
            if (!CB_GET_INT(&w->busy)) return 1;
        }
        else if (st == CB_CLAIMED) {
            size_t at;

            if (epicsInterruptIsInterruptContext()) return 1;
            if (!now) now = (size_t)(epicsMonotonicGet() >> 10) | 1;
            at = CB_GET_SIZE(&w->claimedAt);
            if (at == 0)
                epicsAtomicSetSizeT(&w->claimedAt, now);
            else if (now - at >= CB_STALE_US)
                continue;
            if (++fresh == 2) return 1;
        }
    }
    return 0;
}

static void callbackTask(void *arg)
{
    cbWorker *me = arg;
    cbQueueSet *mySet = &callbackQueue[me->idx >> 8];
    size_t mybit = (size_t)1 << (me->idx & 0xff);
    size_t epoch = 0;
    size_t ready = CB_IDX_NONE(mySet);  /* the stack head as last seen */
    /* me->done as we left it: a requester has taken it if it differs */
    cbNode *done = NULL, *doneLast = NULL;
    int ran = 0;

    taskwdInsert(0, NULL, NULL);
    epicsEventSignal(startStopEvent);

    for (;;) {
        cbNode *nd;
        int more;

        /* busy first, then the queue and the sleepers: a request pushed
         * after this finds us busy and wakes a sleeper itself; one
         * pushed before, and the rest of the queue, is seen here and a
         * sleeper woken for it */
        epicsAtomicSetIntT(&me->busy, 1);
        nd = nextNode(mySet, &ready, &more);
        if (nd) {
            epicsCallback *cb = nd->cb;

            if (CB_GET_SIZE(&mySet->sleepers) &&
                (more || !readyEmpty(mySet) || CB_GET_PTR(&mySet->inbox)))
                pokeSleeper(mySet);
            /* the node before the callback, which may block */
            nd->next = done;
            if (epicsAtomicCmpAndSwapPtrT(&me->done, done, nd) != done) {
                nd->next = NULL;
                epicsAtomicSetPtrT(&me->done, nd);
                done = NULL;
                ran = 0;
            }
            if (!done) doneLast = nd;
            done = nd;
            ran++;
            (*cb->callback)(cb);
            CB_SET_INT_RELEASE(&me->busy, 0);
            if (ran >= CB_FREE_EVERY) {
                if (epicsAtomicCmpAndSwapPtrT(&me->done, done, NULL) == done)
                    nodesRan(mySet, done, doneLast, ran);
                done = NULL;
                ran = 0;
            }
        }
        if (more) continue;
        CB_SET_INT_RELEASE(&me->busy, 0);
        if (done) {
            if (epicsAtomicCmpAndSwapPtrT(&me->done, done, NULL) == done)
                nodesRan(mySet, done, doneLast, ran);
            done = NULL;
            ran = 0;
        }
        /* only off an empty queue: callbackStop() runs what is queued */
        if (!nd && CB_GET_INT(&mySet->shutdown)) break;

        /* announce sleep with a fresh epoch (state, hint bit, count),
         * then look at the inbox and the stack: a request pushed
         * before this point is seen here; one after it sees nAwake==0
         * or our bit, and our SLEEPING state behind it.
         * Leaving the sleep by ourselves counts us awake; if a waker
         * claimed us first, it counted us and its trigger stays stored
         * in the event. */
        {
            size_t sleeping = CB_STATE(++epoch, CB_SLEEPING);
            epicsAtomicSetSizeT(&me->state, sleeping);
            for (;;) {
                size_t m = CB_GET_SIZE(&mySet->sleepers);
                if (epicsAtomicCmpAndSwapSizeT(&mySet->sleepers, m, m | mybit) == m) break;
            }
            epicsAtomicDecrIntT(&mySet->nAwake);
            if (CB_GET_PTR(&mySet->inbox) == NULL && readyEmpty(mySet))
                epicsEventMustWait(me->wake);
            if (epicsAtomicCmpAndSwapSizeT(&me->state, sleeping,
                    CB_STATE(epoch, CB_AWAKE)) == sleeping)
                epicsAtomicIncrIntT(&mySet->nAwake);
            else
                epicsAtomicSetSizeT(&me->state, CB_STATE(epoch, CB_AWAKE));
            takeSleeperBit(mySet, me->idx & 0xff);
            ready = CB_IDX_NONE(mySet);
        }
    }
    if(!epicsAtomicDecrIntT(&mySet->threadsRunning))
        epicsEventSignal(startStopEvent);
    taskwdRemove(0);
}

void callbackStop(void)
{
    int i;

    if (epicsAtomicCmpAndSwapIntT(&cbState, cbRun, cbStop)!=cbRun) return;

    for (i = 0; i < NUM_CALLBACK_PRIORITIES; i++) {
        epicsAtomicSetIntT(&callbackQueue[i].shutdown, 1);
    }

    for (i = 0; i < NUM_CALLBACK_PRIORITIES; i++) {
        cbQueueSet *mySet = &callbackQueue[i];
        int j;

        while (epicsAtomicGetIntT(&mySet->threadsRunning)) {
            for(j=0; j<mySet->threadsConfigured; j++)
                epicsEventSignal(mySet->workers[j].wake);
            epicsEventWaitWithTimeout(startStopEvent, 0.1);
        }
        for(j=0; j<mySet->threadsConfigured; j++) {
            epicsThreadMustJoin(mySet->workers[j].tid);
        }
    }
}

void callbackCleanup(void)
{
    int i;

    if(epicsAtomicCmpAndSwapIntT(&cbState, cbStop, cbInit)!=cbStop) {
        fprintf(stderr, "callbackCleanup() but not stopped\n");
    }

    for (i = 0; i < NUM_CALLBACK_PRIORITIES; i++) {
        cbQueueSet *mySet = &callbackQueue[i];

        int j;

        assert(epicsAtomicGetIntT(&mySet->threadsRunning)==0);
        for(j=0; j<mySet->threadsConfigured; j++) {
            epicsEventDestroy(mySet->workers[j].wake);
        }
        free(mySet->workersRaw);
        mySet->workers = NULL;
        mySet->workersRaw = NULL;
        free(mySet->pool);
        mySet->pool = NULL;
    }

    epicsTimerQueueRelease(timerQueue);
    memset(callbackQueue, 0, sizeof(callbackQueue));
}

void callbackInit(void)
{
    int i;
    int j;
    char threadName[32];

    if (epicsAtomicCmpAndSwapIntT(&cbState, cbInit, cbRun)!=cbInit) {
        fprintf(stderr, "Warning: callbackInit called again before callbackCleanup\n");
        return;
    }

    if(!startStopEvent)
        startStopEvent = epicsEventMustCreate(epicsEventEmpty);

    timerQueue = epicsTimerQueueAllocate(0, epicsThreadPriorityScanHigh);

    for (i = 0; i < NUM_CALLBACK_PRIORITIES; i++) {
        epicsThreadId tid;

        {
            cbQueueSet *q = &callbackQueue[i];
            int k;
            q->idxMask = 1;
            while (q->idxMask < (size_t)callbackQueueSize)
                q->idxMask = q->idxMask * 2 + 1;
            q->pool = callocMustSucceed(callbackQueueSize, sizeof(*q->pool), "callbackInit");
            for (k = 0; k < callbackQueueSize - 1; k++)
                q->pool[k].next = &q->pool[k + 1];
            q->pool[callbackQueueSize - 1].next = NULL;
            q->freeHead = 0;
            q->ready = CB_IDX_NONE(q);
        }
        callbackQueue[i].inbox = NULL;
        callbackQueue[i].nQueued = 0;
        callbackQueue[i].maxQueued = 0;
        callbackQueue[i].sleepers = 0;

        if (callbackQueue[i].threadsConfigured == 0)
            callbackQueue[i].threadsConfigured = callbackThreadsDefault;

        callbackQueue[i].workersRaw = callocMustSucceed(1,
            callbackQueue[i].threadsConfigured * sizeof(*callbackQueue[i].workers) + CB_WORKER_ALIGN,
            "callbackInit");
        callbackQueue[i].workers = (cbWorker *)(((uintptr_t)callbackQueue[i].workersRaw +
                                                 CB_WORKER_ALIGN - 1) & ~(uintptr_t)(CB_WORKER_ALIGN - 1));
        /* workers start awake; each goes to sleep once it finds the queue empty */
        callbackQueue[i].nAwake = callbackQueue[i].threadsConfigured;

        for (j = 0; j < callbackQueue[i].threadsConfigured; j++) {
            cbWorker *w = &callbackQueue[i].workers[j];
            epicsThreadOpts opts = EPICS_THREAD_OPTS_INIT;
            opts.joinable = 1;
            opts.priority = threadPriority[i];
            opts.stackSize = epicsThreadStackBig;
            if (callbackQueue[i].threadsConfigured > 1 )
                sprintf(threadName, "%s-%d", threadNamePrefix[i], j);
            else
                strcpy(threadName, threadNamePrefix[i]);
            w->idx = (i << 8) | j;
            w->wake = epicsEventMustCreate(epicsEventEmpty);
            w->tid = tid = epicsThreadCreateOpt(threadName,
                (EPICSTHREADFUNC)callbackTask, w, &opts);
            if (tid == 0) {
                cantProceed("Failed to spawn callback thread %s\n", threadName);
            } else {
                epicsEventWait(startStopEvent);
                epicsAtomicIncrIntT(&callbackQueue[i].threadsRunning);
            }
        }
    }
}

/* This routine can be called from interrupt context */
int callbackRequest(epicsCallback *pcallback)
{
    int priority;
    int n;
    cbNode *node;
    cbQueueSet *mySet;

    if (!pcallback) {
        epicsInterruptContextMessage("callbackRequest: " ERL_ERROR " pcallback was NULL\n");
        return S_db_notInit;
    }
    if (!pcallback->callback) {
        epicsInterruptContextMessage("callbackRequest: " ERL_ERROR " pcallback->callback was NULL\n");
        return S_db_notInit;
    }
    priority = pcallback->priority;
    if (priority < 0 || priority >= NUM_CALLBACK_PRIORITIES) {
        epicsInterruptContextMessage("callbackRequest: " ERL_ERROR " Bad priority\n");
        return S_db_badChoice;
    }
    mySet = &callbackQueue[priority];
    if (!mySet->workers) {
        epicsInterruptContextMessage("callbackRequest: " ERL_ERROR " Callbacks not initialized\n");
        return S_db_notInit;
    }

    node = nodeAlloc(mySet);
    if (!node) node = nodeReclaim(mySet);
    if (!node) {
        if (epicsAtomicCmpAndSwapIntT(&mySet->queueOverflow, 0, 1) == 0) {
            epicsInterruptContextMessage(fullMessage[priority]);
            epicsAtomicIncrIntT(&mySet->queueOverflows);
        }
        return S_db_bufFull;
    }
    node->cb = pcallback;
    n = epicsAtomicIncrIntT(&mySet->nQueued);
    if (n > CB_GET_INT(&mySet->maxQueued))
        epicsAtomicSetIntT(&mySet->maxQueued, n);

    {
        cbNode *old;
        int awake;
        do {
            old = CB_GET_PTR(&mySet->inbox);
            node->next = old;
        } while (epicsAtomicCmpAndSwapPtrT(&mySet->inbox, old, node) != old);

        /* a worker that is awake and not inside a callback will take
         * this; recruiting more is its job. If every awake worker is
         * inside a callback, or was woken and has not run for
         * CB_STALE_US, or only one was just woken, while one sleeps,
         * wake it now. nAwake lags its claim CAS: a claimer stopped
         * between the claim and its increment lets the claimed worker
         * run and sleep first, so the count can read below zero;
         * anything non-positive means nobody is counted. */
        awake = CB_GET_INT(&mySet->nAwake);
        if (awake <= 0)
            pokeSleeper(mySet);
        else if (awake < mySet->threadsConfigured
                 && CB_GET_SIZE(&mySet->sleepers) && !anyReady(mySet))
            pokeSleeper(mySet);
    }
    return 0;
}

static void ProcessCallback(epicsCallback *pcallback)
{
    dbCommon *pRec;

    callbackGetUser(pRec, pcallback);
    if (!pRec) return;
    dbScanLock(pRec);
    (*pRec->rset->process)(pRec);
    dbScanUnlock(pRec);
}

void callbackSetProcess(epicsCallback *pcallback, int Priority, void *pRec)
{
    callbackSetCallback(ProcessCallback, pcallback);
    callbackSetPriority(Priority, pcallback);
    callbackSetUser(pRec, pcallback);
}

int  callbackRequestProcessCallback(epicsCallback *pcallback,
    int Priority, void *pRec)
{
    callbackSetProcess(pcallback, Priority, pRec);
    return callbackRequest(pcallback);
}

static void notify(void *pPrivate)
{
    epicsCallback *pcallback = (epicsCallback *)pPrivate;
    callbackRequest(pcallback);
}

void callbackRequestDelayed(epicsCallback *pcallback, double seconds)
{
    epicsTimerId timer = (epicsTimerId)pcallback->timer;

    if (timer == 0) {
        timer = epicsTimerQueueCreateTimer(timerQueue, notify, pcallback);
        pcallback->timer = timer;
    }
    epicsTimerStartDelay(timer, seconds);
}

void callbackCancelDelayed(epicsCallback *pcallback)
{
    epicsTimerId timer = (epicsTimerId)pcallback->timer;

    if (timer != 0) {
        epicsTimerCancel(timer);
    }
}

void callbackRequestProcessCallbackDelayed(epicsCallback *pcallback,
    int Priority, void *pRec, double seconds)
{
    callbackSetProcess(pcallback, Priority, pRec);
    callbackRequestDelayed(pcallback, seconds);
}

/* Sync. process of testSyncCallback()
 *
 * 1. For each priority, make a call to callbackRequest() for each worker.
 * 2. Wait until all callbacks are concurrently being executed
 * 3. Last worker to begin executing signals success and begins waking up other workers
 * 4. Last worker to wake signals testSyncCallback() to complete
 */
typedef struct {
    epicsEventId wait_phase2, wait_phase4;
    int nphase2, nphase3;
    epicsCallback cb;
} sync_helper;

static void sync_callback(epicsCallback *cb)
{
    sync_helper *helper;
    callbackGetUser(helper, cb);

    testGlobalLock();

    assert(helper->nphase2 > 0);
    if(--helper->nphase2!=0) {
        /* we are _not_ the last to start. */
        testGlobalUnlock();
        epicsEventMustWait(helper->wait_phase2);
        testGlobalLock();
    }

    /* we are either the last to start, or have been
     * woken by the same and must pass the wakeup along
     */
    epicsEventMustTrigger(helper->wait_phase2);

    assert(helper->nphase2 == 0);
    assert(helper->nphase3 > 0);

    if(--helper->nphase3==0) {
        /* we are the last to wake up.  wake up testSyncCallback() */
        epicsEventMustTrigger(helper->wait_phase4);
    }

    testGlobalUnlock();
}

void testSyncCallback(void)
{
    sync_helper helper[NUM_CALLBACK_PRIORITIES];
    unsigned i;

    testDiag("Begin testSyncCallback()");

    for(i=0; i<NUM_CALLBACK_PRIORITIES; i++) {
        helper[i].wait_phase2 = epicsEventMustCreate(epicsEventEmpty);
        helper[i].wait_phase4 = epicsEventMustCreate(epicsEventEmpty);

        /* no real need to lock here, but do so anyway so that valgrind can establish
         * the locking requirements for sync_helper.
         */
        testGlobalLock();
        helper[i].nphase2 = helper[i].nphase3 = callbackQueue[i].threadsRunning;
        testGlobalUnlock();

        callbackSetUser(&helper[i], &helper[i].cb);
        callbackSetPriority(i, &helper[i].cb);
        callbackSetCallback(sync_callback, &helper[i].cb);

        callbackRequest(&helper[i].cb);
    }

    for(i=0; i<NUM_CALLBACK_PRIORITIES; i++) {
        epicsEventMustWait(helper[i].wait_phase4);
    }

    for(i=0; i<NUM_CALLBACK_PRIORITIES; i++) {
        testGlobalLock();
        epicsEventDestroy(helper[i].wait_phase2);
        epicsEventDestroy(helper[i].wait_phase4);
        testGlobalUnlock();
    }

    testDiag("Complete testSyncCallback()");
}

/* for tests: whether every worker sleeps with nothing queued, running
 * or still counted in use */
int testCallbackIdle(void)
{
    int i, j;

    for (i = 0; i < NUM_CALLBACK_PRIORITIES; i++) {
        cbQueueSet *mySet = &callbackQueue[i];
        size_t all = mySet->threadsConfigured == (int)CB_MAX_WORKERS ?
            (size_t)-1 : ((size_t)1 << mySet->threadsConfigured) - 1;

        if (epicsAtomicGetPtrT(&mySet->inbox) || !readyEmpty(mySet) ||
            epicsAtomicGetIntT(&mySet->nQueued) ||
            epicsAtomicGetIntT(&mySet->nAwake) ||
            epicsAtomicGetSizeT(&mySet->sleepers) != all)
            return 0;
        for (j = 0; j < mySet->threadsConfigured; j++) {
            cbWorker *w = &mySet->workers[j];
            if (CB_ST(epicsAtomicGetSizeT(&w->state)) != CB_SLEEPING ||
                epicsAtomicGetIntT(&w->busy))
                return 0;
        }
    }
    return 1;
}
