/* SPDX-License-Identifier: Apache-2.0 */
#ifndef TITAN_RTAK_MSC_H
#define TITAN_RTAK_MSC_H

int titan_msc_pause(void);
int titan_msc_paused(void);
void titan_msc_resume(int changed);

#endif
