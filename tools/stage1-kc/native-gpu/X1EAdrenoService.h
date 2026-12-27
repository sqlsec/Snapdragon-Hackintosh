// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1EAdrenoService.h: Publishes NativeAdrenoGpuPublished IOService and
// NativeAdrenoUserClient implementing NativeAdrenoABI v2 for Turnip Darwin KMD.

#ifndef X1E_ADRENO_SERVICE_H
#define X1E_ADRENO_SERVICE_H

#include <stdint.h>

void x1eAdrenoRecordSurfaceWrites(const uint64_t *pages, uint32_t count, bool complete,
                                  uint64_t fence, uint32_t ring);
void x1eAdrenoServicePublish();
void x1eAdrenoServiceRefreshTelemetry();
void x1eAdrenoServicePeriodicTelemetry();
void x1eAdrenoServiceIdleTick();
void x1eAdrenoServiceSweepBeforeSlumber();

#endif // X1E_ADRENO_SERVICE_H
