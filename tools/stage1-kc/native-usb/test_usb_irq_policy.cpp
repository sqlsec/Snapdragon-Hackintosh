/*
 * Copyright (c) 2026 Snapdragon-X-Elite-Hackintosh Contributors. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Host ASan/UBSan unit tests for X1E80100 DWC3 xHCI native GICv3 level IRQ policy.
 */

#include "X1EUsbIrqPolicy.h"

#include <assert.h>
#include <stdio.h>

static void
test_w1c_preserves_pcd_and_hse(void)
{
	/* USBSTS has EINT (bit 3) + PCD (bit 4) + HSE (bit 2) set simultaneously. */
	const uint32_t usbsts = (1U << 2) | (1U << 3) | (1U << 4);
	const uint32_t iman[3] = { 0x3U, 0x2U, 0x0U };
	const uint32_t erdp[3] = { 0x0U, 0x8U, 0x0U };

	auto ack = x1e_usb_irq_classify(usbsts, iman, erdp);
	/* MUST clear ONLY bit 3 (EINT) — NEVER touch PCD (bit 4) or HSE (bit 2)! */
	assert(ack.w1c_usbsts == X1E_XHCI_USBSTS_EINT_BIT);
	assert(ack.had_eint);
	/* IR[0] has IP=1 -> W1C & deliver; IR[1] has EHB=1 -> deliver only; IR[2] idle */
	assert(ack.w1c_iman_mask == 0x1U);
	assert(ack.deliver_mask == 0x3U);

	/* Idle controller: zero writes, zero delivery */
	const uint32_t idle_iman[3] = { 0x2U, 0x2U, 0x0U };
	const uint32_t idle_erdp[3] = { 0x0U, 0x0U, 0x0U };
	ack = x1e_usb_irq_classify(0x10U /* PCD only, no EINT */, idle_iman, idle_erdp);
	assert(ack.w1c_usbsts == 0U);
	assert(!ack.had_eint);
	assert(ack.w1c_iman_mask == 0U);
	assert(ack.deliver_mask == 0U);
}

static void
test_storm_guard(void)
{
	uint64_t ws = 0ULL;
	uint32_t wc = 0U;

	/* Normal traffic across multiple 100 ms windows never trips */
	for (uint64_t t = 1000ULL; t < 1000000000ULL; t += 1000000ULL) {
		assert(!x1e_usb_irq_storm_check(t, &ws, &wc));
	}

	/* Burst of 50,000 IRQs within 10 ms trips storm fallback on exact 50,000th */
	ws = 0ULL;
	wc = 0U;
	bool tripped = false;
	for (uint32_t i = 1; i <= X1E_XHCI_STORM_LIMIT; i++) {
		tripped = x1e_usb_irq_storm_check(500000000ULL + i * 100ULL, &ws, &wc);
		if (i < X1E_XHCI_STORM_LIMIT) {
			assert(!tripped);
		}
	}
	assert(tripped);
}

static void
test_event_wait_policy(void)
{
	assert(x1e_usb_irq_event_wait_ms(false, true, false) == 0U);
	assert(x1e_usb_irq_event_wait_ms(true, false, false) == 0U);
	assert(x1e_usb_irq_event_wait_ms(true, true, true) == 0U);
	assert(x1e_usb_irq_event_wait_ms(true, true, false) == X1E_XHCI_SAFETY_SWEEP_MS);
}

int
main(void)
{
	test_w1c_preserves_pcd_and_hse();
	test_storm_guard();
	test_event_wait_policy();
	printf("test_usb_irq_policy: all assertions passed\n");
	return 0;
}
