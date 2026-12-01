/*************************************************************************\
* Copyright (c) 2026 Grass Wang
* SPDX-License-Identifier: EPICS
* EPICS BASE is distributed subject to a Software License Agreement found
* in file LICENSE that is included with this distribution.
\*************************************************************************/

#include "dbAccess.h"
#include "dbEvent.h"
#include "dbUnitTest.h"
#include "errlog.h"
#include "epicsStdio.h"
#include "testMain.h"

void recTestIoc_registerRecordDeviceDriver(struct dbBase *);

static void resetCounters(void)
{
    testdbPutFieldOk("firstCounter", DBF_DOUBLE, 0.0);
    testdbPutFieldOk("secondCounter", DBF_DOUBLE, 0.0);
    testdbPutFieldOk("forwardCounter", DBF_DOUBLE, 0.0);
}

static void processRecord(const char *record)
{
    char processField[32];

    epicsSnprintf(processField, sizeof(processField), "%s.PROC", record);
    testdbPutFieldOk(processField, DBF_LONG, 1);
    testSyncCallback();
}

static void testNamedEvent(void)
{
    resetCounters();

    testDiag("event record posts its database-configured named event");
    processRecord("event");
    testdbGetFieldEqual("firstCounter", DBF_DOUBLE, 1.0);
    testdbGetFieldEqual("secondCounter", DBF_DOUBLE, 0.0);
    testdbGetFieldEqual("forwardCounter", DBF_DOUBLE, 1.0);
}

static void testValueRetarget(void)
{
    resetCounters();
    testdbPutFieldOk("event.VAL", DBF_STRING, "SecondEvent");

    testDiag("writing VAL retargets the event handle");
    processRecord("event");
    testdbGetFieldEqual("firstCounter", DBF_DOUBLE, 0.0);
    testdbGetFieldEqual("secondCounter", DBF_DOUBLE, 1.0);
    testdbGetFieldEqual("forwardCounter", DBF_DOUBLE, 1.0);
}

static void testEmptyEventName(void)
{
    resetCounters();
    testdbPutFieldOk("event.VAL", DBF_STRING, "");

    testDiag("clearing the event name stops named events but keeps the forward link");
    processRecord("event");
    testdbGetFieldEqual("firstCounter", DBF_DOUBLE, 0.0);
    testdbGetFieldEqual("secondCounter", DBF_DOUBLE, 0.0);
    testdbGetFieldEqual("forwardCounter", DBF_DOUBLE, 1.0);
}

static void testLinkedEventNames(void)
{
    resetCounters();

    testDiag("Soft Channel reads an event name from INP");
    testdbPutFieldOk("eventName", DBF_STRING, "FirstEvent");
    processRecord("softEvent");
    testdbGetFieldEqual("softEvent", DBF_STRING, "FirstEvent");
    testdbGetFieldEqual("softEvent.UDF", DBF_UCHAR, 0);
    testdbGetFieldEqual("firstCounter", DBF_DOUBLE, 1.0);
    testdbGetFieldEqual("secondCounter", DBF_DOUBLE, 0.0);

    testDiag("Soft Channel retargets when INP changes");
    testdbPutFieldOk("eventName", DBF_STRING, "SecondEvent");
    processRecord("softEvent");
    testdbGetFieldEqual("softEvent", DBF_STRING, "SecondEvent");
    testdbGetFieldEqual("softEvent.UDF", DBF_UCHAR, 0);
    testdbGetFieldEqual("firstCounter", DBF_DOUBLE, 1.0);
    testdbGetFieldEqual("secondCounter", DBF_DOUBLE, 1.0);
}

static void testValueMonitor(void)
{
    testMonitor *monitor;

    resetCounters();
    testdbPutFieldOk("event.VAL", DBF_STRING, "FirstEvent");
    monitor = testMonitorCreate("event", DBE_VALUE, 0);
    testMonitorSync(monitor);
    (void)testMonitorCount(monitor, 1);

    testDiag("processing unchanged VAL posts a value monitor");
    processRecord("event");
    testMonitorSync(monitor);
    testOk(testMonitorCount(monitor, 1) == 1,
        "processing unchanged VAL posts one value monitor");

    testMonitorDestroy(monitor);
}

MAIN(eventTest)
{
    testPlan(44);

    testdbPrepare();
    testdbReadDatabase("recTestIoc.dbd", NULL, NULL);
    recTestIoc_registerRecordDeviceDriver(pdbbase);
    testdbReadDatabase("eventTest.db", NULL, NULL);

    eltc(0);
    testIocInitOk();
    eltc(1);

    testNamedEvent();
    testValueRetarget();
    testEmptyEventName();
    testLinkedEventNames();
    testValueMonitor();

    testIocShutdownOk();
    testdbCleanup();

    return testDone();
}
