/*************************************************************************\
* Copyright (c) 2021,2026 Paul Scherrer Institute
* SPDX-License-Identifier: EPICS
* EPICS BASE is distributed subject to a Software License Agreement found
* in file LICENSE that is included with this distribution.
\*************************************************************************/

/*
 *  Author: Dirk Zimoch <dirk.zimoch@psi.ch>
 */

#include <stdio.h>
#include <string.h>

#include "chfPlugin.h"
#include "dbStaticLib.h"
#include "dbAccessDefs.h"
#include "epicsExit.h"
#include "freeList.h"
#include "epicsString.h"
#include "epicsExport.h"

enum longStrChoice {no, yes, automatic};

typedef struct myStruct {
    DBENTRY dbentry;
    enum longStrChoice longStr;
    char name[40];  /* arbitrary size, we better had dynamic strings */
} myStruct;

static void* myStructFreeList;

static const
chfPluginEnumType longStrEnum[] = {{"no",0}, {"off",0}, {"yes",1}, {"on",1}, {"auto",2}, {NULL, 0}};

static const chfPluginArgDef opts[] = {
    chfString (myStruct, name,    "name",    1, 0),
    chfString (myStruct, name,    "n",       1, 0),
    chfEnum   (myStruct, longStr, "longstr", 0, 1, longStrEnum),
    chfEnum   (myStruct, longStr, "l",       0, 1, longStrEnum),
    chfPluginArgEnd
};

static void* allocPvt(enum longStrChoice longStr)
{
    myStruct *my = (myStruct*) freeListCalloc(myStructFreeList);
    if (!my) return NULL;
    my->longStr = longStr;
    return my;
}

static void* allocPvt_auto(void)
{
    return allocPvt(automatic);
}

static void* allocPvt_long(void)
{
    return allocPvt(yes);
}

static void freePvt(void *pvt)
{
    freeListFree(myStructFreeList, pvt);
}

static void dtor(db_field_log *pfl)
{
    free(pfl->u.r.field);
}

static db_field_log* filter(void* pvt, dbChannel *chan, db_field_log *pfl)
{
    myStruct *my = (myStruct*) pvt;
    const char* info = dbGetInfoString(&my->dbentry);
    size_t len = strlen(info)+1;

    if (pfl->type == dbfl_type_ref && pfl->dtor)
        pfl->dtor(pfl);
    pfl->type = dbfl_type_ref;

    pfl->u.r.field = epicsStrDup(info);
    pfl->dtor = dtor;

    if (my->longStr) {
        pfl->field_type = DBF_CHAR;
        pfl->field_size = 1;
        pfl->no_elements = len;
    } else {
        pfl->field_type = DBF_STRING;
        pfl->no_elements = 1;
        pfl->field_size = len;
        /* note: We do not truncate here. CA does that later. Give PVA a chance to read the whole string in the future. */
    }
    return pfl;
}

static long channel_open(dbChannel *chan, void *pvt)
{
    myStruct *my = (myStruct*) pvt;
    DBENTRY* pdbe = &my->dbentry;

    dbInitEntryFromAddr(&chan->addr, pdbe);
    return dbFindInfo(pdbe, my->name);
}

static void channelRegisterPre(dbChannel *chan, void *pvt,
    chPostEventFunc **cb_out, void **arg_out, db_field_log *pfl)
{
    myStruct *my = (myStruct*) pvt;
    size_t len = strlen(dbGetInfoString(&my->dbentry)) + 1;
    if (my->longStr ==  automatic) {
        my->longStr = len > MAX_STRING_SIZE;
    }
    if (my->longStr) {
        pfl->field_type = DBF_CHAR;
        pfl->field_size = 1;
        pfl->no_elements = len;
    } else {
        pfl->field_type = DBF_STRING;
        pfl->no_elements = 1;
        pfl->field_size = len;
    }
    *cb_out = filter;
    *arg_out = pvt;
}

static void channel_report(dbChannel *chan, void *pvt, int level,
    const unsigned short indent)
{
    myStruct *my = (myStruct*) pvt;
    printf("%*sInfo: name=\"%s\"\n", indent, "",
           my->name);
}

static chfPluginIf pif_auto = {
    allocPvt_auto,
    freePvt,
    NULL, /* parse_error, */
    NULL, /* parse_ok, */
    channel_open,
    channelRegisterPre,
    NULL, /* channelRegisterPost, */
    channel_report,
    NULL /* channel_close */
};

static chfPluginIf pif_long = {
    allocPvt_long,
    freePvt,
    NULL, /* parse_error, */
    NULL, /* parse_ok, */
    channel_open,
    channelRegisterPre,
    NULL, /* channelRegisterPost, */
    channel_report,
    NULL /* channel_close */
};

static void infoShutdown(void* ignore)
{
    if (myStructFreeList)
        freeListCleanup(myStructFreeList);
    myStructFreeList = NULL;
}

static void infoInitialize(void)
{
    if (!myStructFreeList)
        freeListInitPvt(&myStructFreeList, sizeof(myStruct), 64);

    chfPluginRegister("info",  &pif_auto, opts);
    chfPluginRegister("info$", &pif_long, opts);
    epicsAtExit(infoShutdown, NULL);
}

epicsExportRegistrar(infoInitialize);
