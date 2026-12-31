/*************************************************************************\
* Copyright (c) 2026 Paul Scherrer Institute
* SPDX-License-Identifier: EPICS
* EPICS BASE is distributed subject to a Software License Agreement found
* in file LICENSE that is included with this distribution.
\*************************************************************************/

/*
 *  Author: Dirk Zimoch <dirk.zimoch@psi.ch>
 */

#include <string.h>

#include "dbStaticLib.h"
#include "dbAccessDefs.h"
#include "db_field_log.h"
#include "dbCommon.h"
#include "dbChannel.h"
#include "registry.h"
#include "chfPlugin.h"
#include "errlog.h"
#include "dbmf.h"
#include "epicsUnitTest.h"
#include "dbUnitTest.h"
#include "epicsTime.h"
#include "testMain.h"
#include "osiFileName.h"

void filterTest_registerRecordDeviceDriver(struct dbBase *);

static void testMatch(db_field_log *pfl, const char* expected, int expected_type) {
    testOk(pfl->field_type == expected_type, "expected field_type %s", pamapdbfType[expected_type].strvalue);
    testOk(pfl->u.r.field && !strcmp(pfl->u.r.field, expected), "matching \"%s\"", expected);
}

static void fl_reset(db_field_log *pfl) {
    memset(pfl, 0, sizeof(*pfl));
    pfl->type = dbfl_type_val;
}

typedef enum {shortstring, longstring, automatic} stringtype;

static void test_single_filter(const char* pattern, const char* name, const char* expected, stringtype t)
{
    dbChannel *pch;
    db_field_log fl;
    db_field_log *pfl;
    char chan_name[100];
    sprintf(chan_name, pattern, name);
    testOk(!!(pch = dbChannelCreate(chan_name)),
           "dbChannel created: %s", chan_name);
    if (!pch)
        testAbort("Channel not created");
    testOk(!dbChannelOpen(pch) == !!expected, "dbChannel with %s filter", expected ? "valid" : "invalid");
    fl_reset(&fl);
    pfl = dbChannelRunPreChain(pch, &fl);

    /* compare filter result with field value */
    if (expected)
        testMatch(pfl, expected,
            t == automatic ? strlen(expected) >= MAX_STRING_SIZE ? DBF_CHAR : DBF_STRING :
            t == shortstring ? DBF_STRING : DBF_CHAR);
    dbChannelDelete(pch);
}

static void test_filter(const chFilterPlugin *plug, const char* name) {
     /* get info field of record "x" through db */
    DBENTRY dbe;
    dbInitEntry(pdbbase, &dbe);
    dbFindRecord(&dbe, "x");
    dbFindInfo(&dbe, name);
    const char* info_value = dbGetInfoString(&dbe);
    dbFinishEntry(&dbe);
    testDiag("info \"%s\" = \"%s\"", name, info_value);
    if (strlen(name) >= 40) {
        /* exceeding info filter implementation limit */
        info_value = NULL;
    }

    test_single_filter("x.{info:{name:\"%s\"}}", name, info_value, automatic);
    test_single_filter("x.VAL{info:{n:\"%s\"}}", name, info_value, automatic);
    test_single_filter("x.PACT{info$:{\"name\":\"%s\"}}", name, info_value, longstring);
    test_single_filter("x.DESC{info:{n:\"%s\",l:\"yes\"}}", name, info_value, longstring);
    test_single_filter("x.{info:{n:\"%s\",l:1}}", name, info_value, longstring);
    test_single_filter("x.{info$:{n:\"%s\",l:\"off\"}}", name, info_value, shortstring);
}

MAIN(infoFieldTest)
{
    const char myname[] = "info";

    const int valid_info_fields = 6;
    const int invalid_info_fields = 3;

    testPlan(1 + 24*valid_info_fields + 12*invalid_info_fields);

    testdbPrepare();

    testdbReadDatabase("filterTest.dbd", NULL, NULL);

    filterTest_registerRecordDeviceDriver(pdbbase);

    testdbReadDatabase("xRecord.db", NULL, NULL);

    eltc(0);
    testIocInitOk();
    eltc(1);


    const chFilterPlugin *plug = dbFindFilter(myname, strlen(myname));
    if (!plug)
        testAbort("Plugin '%s' not registered", myname);
    testPass("plugin '%s' registered correctly", myname);

    /* 6 valid info fields */
    test_filter(plug, "TEST");
    test_filter(plug, "aLongString");
    test_filter(plug, "OnTheEdge");
    test_filter(plug, "OverTheEdge");
    test_filter(plug, "Q:group");
    test_filter(plug, "autosaveFields_pass0");
    /* 3 invalid info fields */
    test_filter(plug, "DoesNotExist");
    test_filter(plug, "MuchTooLongInfoFieldNameExceedingOurImplementationLimits");
    test_filter(plug, "");

    testIocShutdownOk();

    testdbCleanup();

    return testDone();
}
