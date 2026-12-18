/*************************************************************************\
* SPDX-License-Identifier: EPICS
* EPICS BASE is distributed subject to a Software License Agreement found
* in file LICENSE that is included with this distribution.
\*************************************************************************/

/* Tests for dbCompleteRecord(), the IOC shell tab-completion helper
 * for record name arguments.
 */

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include <dbAccess.h>
#include <dbStaticLib.h>
#include <dbStaticPvt.h>
#include <dbUnitTest.h>
#include <testMain.h>

static void freeMatches(char **m)
{
    char **p;
    if(!m)
        return;
    for(p = m; *p; p++)
        free(*p);
    free(m);
}

/* Check the result of completing 'word'.
 * 'subst' is the expected replacement text (ret[0]), or NULL to expect
 * no completion at all.  It is followed by the expected list of
 * alternatives, terminated by NULL.  A unique match is a single
 * alternative equal to 'subst'.
 */
static void testComplete(const char *word, const char *subst, ...)
{
    char **m = dbCompleteRecord(word);
    va_list ap;
    const char *exp;
    size_t i = 1u;
    int ok = 1;

    testDiag("complete '%s'", word);

    if(!subst) {
        testOk(m==NULL, "'%s' -> no completion", word);
        freeMatches(m);
        return;
    }

    if(!testOk(m!=NULL, "'%s' -> some completion", word)) {
        testSkip(2, "no result");
        return;
    }

    testOk(m[0] && strcmp(m[0], subst)==0,
           "'%s' substitutes '%s' (got '%s')", word, subst, m[0] ? m[0] : "(null)");

    va_start(ap, subst);
    while((exp = va_arg(ap, const char*)) != NULL) {
        if(!m[i] || strcmp(m[i], exp)!=0) {
            testDiag("  alternative %u expected '%s' got '%s'",
                     (unsigned)i, exp, m[i] ? m[i] : "(null)");
            ok = 0;
            break;
        }
        i++;
    }
    va_end(ap);
    if(ok && m[i]) {
        testDiag("  unexpected extra alternative '%s'", m[i]);
        ok = 0;
    }
    testOk(ok, "'%s' alternatives as expected", word);

    freeMatches(m);
}

void dbTestIoc_registerRecordDeviceDriver(struct dbBase *);

MAIN(dbCompleteRecordTest)
{
    testPlan(13);
    testdbPrepare();

    testDiag("No database loaded yet");
    testOk(pdbbase==NULL && dbCompleteRecord("xyz")==NULL,
           "no completion (and no crash) before a DBD is loaded");
    testOk(dbCompleteRecord(NULL)==NULL, "no completion of a NULL word");

    testdbReadDatabase("dbTestIoc.dbd", NULL, NULL);
    dbTestIoc_registerRecordDeviceDriver(pdbbase);
    testdbReadDatabase("dbCompleteRecordTest.db", NULL, NULL);

    testDiag("Record name completion");
    testComplete("CA", "CA_TESTS:",
                 "CA_TESTS:DONE", "CA_TESTS:LONG", "CA_TESTS:SEQ", NULL);
    testComplete("CA_TESTS:S", "CA_TESTS:SEQ", "CA_TESTS:SEQ", NULL);
    testComplete("CA_TESTS:", "CA_TESTS:",
                 "CA_TESTS:DONE", "CA_TESTS:LONG", "CA_TESTS:SEQ", NULL);

    testDiag("No record matches");
    testComplete("NOSUCH", NULL);
    testComplete("CA_TESTS:X", NULL);

    testdbCleanup();

    return testDone();
}
