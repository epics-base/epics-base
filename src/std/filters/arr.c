/*************************************************************************\
* Copyright (c) 2010 Brookhaven National Laboratory.
* Copyright (c) 2010 Helmholtz-Zentrum Berlin
*     fuer Materialien und Energie GmbH.
* EPICS BASE is distributed subject to a Software License Agreement found
* in file LICENSE that is included with this distribution.
\*************************************************************************/

/*
 *  Author: Ralph Lange <Ralph.Lange@bessy.de>
 */

#include <limits.h>
#include <stdio.h>

#include <freeList.h>
#include <dbAccess.h>
#include <dbExtractArray.h>
#include <db_field_log.h>
#include <dbLock.h>
#include <recSup.h>
#include <special.h>
#include <chfPlugin.h>
#include <errlog.h>
#include <epicsExport.h>

typedef struct myStruct {
    epicsInt32 start;
    epicsInt32 incr;
    epicsInt32 end;
    void *arrayFreeList;
    size_t arraySize;   /* size of the buffers in arrayFreeList */
    long no_elements;
} myStruct;

static void *myStructFreeList;

static const
chfPluginArgDef opts[] = {
    chfInt32 (myStruct, start, "s", 0, 1),
    chfInt32 (myStruct, incr, "i", 0, 1),
    chfInt32 (myStruct, end, "e", 0, 1),
    chfPluginArgEnd
};

static void * allocPvt(void)
{
    myStruct *my = (myStruct*) freeListCalloc(myStructFreeList);
    if (!my) return NULL;

    my->incr = 1;
    my->end = -1;
    return (void *) my;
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

static void freeArray(db_field_log *pfl) {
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
static long wrapArrayIndices(long *start, const long increment, long *end, const long no_elements) {
    long len = 0;

    if (*start < 0) *start = no_elements + *start;
    if (*start < 0) *start = 0;
    if (*start > no_elements) *start = no_elements;

    if (*end < 0) *end = no_elements + *end;
    if (*end < 0) *end = 0;
    if (*end >= no_elements) *end = no_elements - 1;

    if (*end - *start >= 0) len = 1 + (*end - *start) / increment;
    return len;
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

static db_field_log* filter(void* pvt, dbChannel *chan, db_field_log *pfl) {
    myStruct *my = (myStruct*) pvt;
    struct dbCommon *prec;
    struct rset *prset;
    long start = my->start;
    long end = my->end;
    long nTarget = 0;
    long offset = 0;
    long nSource = chan->addr.no_elements;

    /* Only array data */
    if (pfl->type == dbfl_type_val) {
        return pfl;

    /* Extract from record */
    } else if (pfl->type == dbfl_type_rec) {
        if (chan->addr.special == SPC_DBADDR &&
            nSource > 1 &&
            (prset = dbGetRset(&chan->addr)) &&
            prset->get_array_info)
        {
            void *pfieldsave = chan->addr.pfield;
            prec = dbChannelRecord(chan);
            dbScanLock(prec);
            prset->get_array_info(&chan->addr, &nSource, &offset);
            nTarget = wrapArrayIndices(&start, my->incr, &end, nSource);
            pfl->type = dbfl_type_ref;
            pfl->stat = prec->stat;
            pfl->sevr = prec->sevr;
            pfl->time = prec->time;
            pfl->field_type = chan->addr.field_type;
            pfl->field_size = chan->addr.field_size;
            pfl->no_elements = 0;
            if (nTarget) {
                void *pdst = allocArray(my, nTarget, pfl->field_size);
                if (pdst) {
                    pfl->u.r.dtor = freeArray;
                    pfl->u.r.pvt = my->arrayFreeList;
                    offset = (offset + start) % chan->addr.no_elements;
                    /* must do the wrap-around with the original no_elements */
                    dbExtractArrayFromRec(&chan->addr, pdst, nTarget,
                        chan->addr.no_elements, offset, my->incr);
                    pfl->u.r.field = pdst;
                    pfl->no_elements = nTarget;
                }
            }
            dbScanUnlock(prec);
            chan->addr.pfield = pfieldsave;
        }

    /* Extract from buffer */
    } else if (pfl->type == dbfl_type_ref) {
        void *psrc = pfl->u.r.field;
        void *pdst = NULL;

        nSource = pfl->no_elements;
        nTarget = wrapArrayIndices(&start, my->incr, &end, nSource);
        pfl->no_elements = nTarget;
        if (nTarget) {                                        /* Copy the data out */
            pdst = allocArray(my, nTarget, pfl->field_size);
            if (!pdst) {
                /* no buffer: no data */
                pfl->no_elements = 0;
                return pfl;
            }
            offset = start;
            dbExtractArrayFromBuf(psrc, pdst, pfl->field_size, pfl->field_type, nTarget, nSource, offset, my->incr);
        }
        if (pfl->u.r.dtor) pfl->u.r.dtor(pfl);
        if (nTarget) {
            pfl->u.r.dtor = freeArray;
            pfl->u.r.pvt = my->arrayFreeList;
            pfl->u.r.field = pdst;
        }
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

static void channel_report(dbChannel *chan, void *pvt, int level, const unsigned short indent)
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

static void arrInitialize(void)
{
    static int firstTime = 1;

    if (!firstTime) return;
    firstTime = 0;

    if (!myStructFreeList)
        freeListInitPvt(&myStructFreeList, sizeof(myStruct), 64);

    chfPluginRegister("arr", &pif, opts);
}

epicsExportRegistrar(arrInitialize);
