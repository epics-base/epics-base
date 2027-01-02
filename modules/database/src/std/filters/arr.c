/*************************************************************************\
* Copyright (c) 2010 Brookhaven National Laboratory.
* Copyright (c) 2010 Helmholtz-Zentrum Berlin
*     fuer Materialien und Energie GmbH.
* SPDX-License-Identifier: EPICS
* EPICS BASE is distributed subject to a Software License Agreement found
* in file LICENSE that is included with this distribution.
\*************************************************************************/

/*
 *  Author: Ralph Lange <Ralph.Lange@bessy.de>
 */

#include <limits.h>
#include <stdio.h>

#include "chfPlugin.h"
#include "dbAccessDefs.h"
#include "dbExtractArray.h"
#include "db_field_log.h"
#include "dbLock.h"
#include "epicsExit.h"
#include "errlog.h"
#include "freeList.h"
#include "epicsExport.h"

typedef struct myStruct {
    epicsInt32 start;
    epicsInt32 incr;
    epicsInt32 end;
    void *arrayFreeList;
    size_t arraySize;   /* size of the buffers in arrayFreeList */
    long no_elements;
} myStruct;

static void *myStructFreeList;

static const chfPluginArgDef opts[] = {
    chfInt32 (myStruct, start, "s", 0, 1),
    chfInt32 (myStruct, incr, "i", 0, 1),
    chfInt32 (myStruct, end, "e", 0, 1),
    chfPluginArgEnd
};

static void * allocPvt(void)
{
    myStruct *my = (myStruct*) freeListCalloc(myStructFreeList);
    if (!my) return NULL;

    /* defaults */
    my->start = 0;
    my->incr = 1;
    my->end = -1;
    return my;
}

static void freePvt(void *pvt)
{
    myStruct *my = (myStruct*) pvt;

    if (my->arrayFreeList) freeListCleanup(my->arrayFreeList);
    freeListFree(myStructFreeList, pvt);
}

static int parse_ok(void *pvt)
{
    myStruct *my = (myStruct*) pvt;

    if (my->incr <= 0) my->incr = 1;
    return 0;
}

static void freeArray(db_field_log *pfl)
{
    if (pfl->type == dbfl_type_ref) {
        freeListFree(pfl->u.r.pvt, pfl->u.r.field);
    }
}

/*
 * Get a buffer for the result.
 *
 * channelRegisterPost() sets the size, so that any result fits.  The check makes
 * sure that a mistake there can't lead to writing past the end of the buffer.
 * Don't use assert(): it would suspend the thread, while the record is locked.
 */
static void *allocArray(const myStruct *my, long nTarget, short field_size)
{
    if (!my->arrayFreeList || (size_t) nTarget * field_size > my->arraySize) {
        errlogPrintf("arr filter: %ld elements of size %d don't fit in buffer\n",
            nTarget, field_size);
        return NULL;
    }
    return freeListCalloc(my->arrayFreeList);
}

/*
 * Convert the indices of a filter to indices into an array with no_elements
 * elements.
 *
 * Preconditions:
 *   increment > 0, no_elements >= 0
 *   (no_elements is 0 for an empty array, or if a previous filter selected
 *   no elements)
 *
 * Postconditions:
 *   0 <= *start <= no_elements
 *   0 <= *end < no_elements, or *end == -1 if no_elements == 0
 *   If the result is > 0: *start <= *end, so *start is a valid index
 *
 * Returns the number of selected elements, 0 <= result <= no_elements
 */
static long wrapArrayIndices(long *start, const long increment, long *end,
    const long no_elements)
{
    if (*start < 0) *start = no_elements + *start;
    if (*start < 0) *start = 0;
    if (*start > no_elements) *start = no_elements;

    if (*end < 0) *end = no_elements + *end;
    if (*end < 0) *end = 0;
    if (*end >= no_elements) *end = no_elements - 1;

    if (*end - *start >= 0)
        return 1 + (*end - *start) / increment;
    else
        return 0;
}

/*
 * Largest number of elements that the filter can select from any array with
 * up to no_elements elements.
 *
 * This can be more than what is selected from a full array: indices that count
 * from the end move with the current length, so e.g. [-10:8] selects 3 elements
 * from an array of 16, but 9 elements from an array of 9.
 *
 * Preconditions:
 *   increment > 0, no_elements > 0
 *
 * Postconditions:
 *   0 <= result <= no_elements
 *   For any n with 0 <= n <= no_elements, wrapArrayIndices() returns no more
 *   than this result
 */
static long maxTargetElements(const long start, const long increment,
    const long end, const long no_elements)
{
    long first = start;
    long last = end;
    long length = no_elements;
    long nFull = wrapArrayIndices(&first, increment, &last, no_elements);
    long nShort;

    /* With a fixed start, the full array always gives the most elements */
    if (start >= 0)
        return nFull;

    if (end < 0) {
        /* Both indices move together, until they are clipped to element 0 */
        length = 1;
    } else {
        /* The longest array that is still selected from its first element
         * to its last.
         */
        if (start > -length) length = -start;
        if (end < length - 1) length = end + 1;
    }
    first = start;
    last = end;
    nShort = wrapArrayIndices(&first, increment, &last, length);

    return nShort > nFull ? nShort : nFull;
}

/* Limit value to the range -max ... max */
static epicsInt32 limitIndex(epicsInt32 value, long max)
{
    if (value < -max) return (epicsInt32) -max;
    if (value > max) return (epicsInt32) max;
    return value;
}

static db_field_log* filter(void* pvt, dbChannel *chan, db_field_log *pfl)
{
    myStruct *my = (myStruct*) pvt;
    int must_lock;
    long start = my->start;
    long end = my->end;
    long nTarget;
    void *pTarget;
    long offset = 0;
    long nSource = pfl->no_elements;
    void *pSource = pfl->u.r.field;

    switch (pfl->type) {
    case dbfl_type_val:
        /* TODO Treat scalars as arrays with 1 element */
        break;

    case dbfl_type_ref:
        /* Links (as long strings) are not arrays of characters in the record.
         * dbGet() creates the string and never uses a copy.
         */
        if (pfl->field_type >= DBF_INLINK && pfl->field_type <= DBF_FWDLINK)
            break;

        /* No elements left from a previous filter also counts as a copy: don't
         * go back to the record in that case.
         */
        must_lock = !dbfl_has_copy(pfl);
        if (must_lock) {
            dbScanLock(dbChannelRecord(chan));
            dbChannelGetArrayInfo(chan, &pSource, &nSource, &offset);
        }
        nTarget = wrapArrayIndices(&start, my->incr, &end, nSource);
        if (nTarget > 0) {
            /* copy the data */
            pTarget = allocArray(my, nTarget, pfl->field_size);
            if (pTarget) {
                /* must do the wrap-around with the original no_elements */
                offset = (offset + start) % pfl->no_elements;
                dbExtractArray(pSource, pTarget, pfl->field_size,
                    nTarget, pfl->no_elements, offset, my->incr);
                if (pfl->dtor) pfl->dtor(pfl);
                pfl->u.r.field = pTarget;
                pfl->dtor = freeArray;
                pfl->u.r.pvt = my->arrayFreeList;
            } else {
                /* no buffer: no data */
                nTarget = 0;
            }
        }
        /* adjust no_elements (even if zero elements remain) */
        pfl->no_elements = nTarget;
        if (must_lock)
            dbScanUnlock(dbChannelRecord(chan));
        break;
    }
    return pfl;
}

static void channelRegisterPost(dbChannel *chan, void *pvt,
    chPostEventFunc **cb_out, void **arg_out, db_field_log *probe)
{
    myStruct *my = (myStruct*) pvt;
    long max = 0;

    if (probe->no_elements <= 1) return;    /* array data only */

    /* Keep extreme values from clients out of all later calculations.  This does
     * not change the result for any array with up to no_elements elements.
     */
    my->start = limitIndex(my->start, probe->no_elements);
    my->end = limitIndex(my->end, probe->no_elements);
    my->incr = limitIndex(my->incr, probe->no_elements);

    /* Clients and later filters use this as the upper limit, so it must cover
     * arrays of any length, not just a full one.
     */
    max = maxTargetElements(my->start, my->incr, my->end, probe->no_elements);
    if (max) {
        size_t size = (size_t) max * probe->field_size;

        /* Free lists use int for sizes.  Without a free list for a larger
         * result, the filter reports an error and returns no elements.
         */
        if (!my->arrayFreeList && size <= INT_MAX / 2) {
            my->arraySize = size;
            freeListInitPvt(&my->arrayFreeList, (int) size, 2);
        }
    }
    probe->no_elements = my->no_elements = max;
    *cb_out = filter;
    *arg_out = pvt;
}

static void channel_report(dbChannel *chan, void *pvt, int level,
    const unsigned short indent)
{
    myStruct *my = (myStruct*) pvt;
    printf("%*sArray (arr): start=%d, incr=%d, end=%d\n", indent, "",
           my->start, my->incr, my->end);
}

static chfPluginIf pif = {
    allocPvt,
    freePvt,

    NULL, /* parse_error, */
    parse_ok,

    NULL, /* channel_open, */
    NULL, /* channelRegisterPre, */
    channelRegisterPost,
    channel_report,
    NULL /* channel_close */
};

static void arrShutdown(void* ignore)
{
    if(myStructFreeList)
        freeListCleanup(myStructFreeList);
    myStructFreeList = NULL;
}

static void arrInitialize(void)
{
    if (!myStructFreeList)
        freeListInitPvt(&myStructFreeList, sizeof(myStruct), 64);

    chfPluginRegister("arr", &pif, opts);
    epicsAtExit(arrShutdown, NULL);
}

epicsExportRegistrar(arrInitialize);
