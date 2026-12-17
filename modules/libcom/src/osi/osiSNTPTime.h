/*************************************************************************\
* Copyright (c) 2008 UChicago Argonne LLC, as Operator of Argonne
*     National Laboratory.
* SPDX-License-Identifier: EPICS
* EPICS BASE is distributed subject to a Software License Agreement found
* in file LICENSE that is included with this distribution.
\*************************************************************************/

#ifndef INC_osiSNTPTime_H
#define INC_osiSNTPTime_H

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Simple NTP Time Provider
 *
 * Poll the NTP server every 60 seconds and update EPICS time
 */

void SNTPTime_Init(int priority);
void SNTPTime_Shutdown(void *dummy);
int  SNTPTime_Report(int level);

#ifdef __cplusplus
}
#endif

#endif
