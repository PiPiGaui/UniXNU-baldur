/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * BaldurAudio Glue & Startup Orchestrator.
 */
#include <stdint.h>
#include <IOKit/IOLib.h>
#include "../BaldurHardware.h"
#include "../BaldurPlatformIpc/BaldurPlatformIpc.h"
#include "BaldurAudio.h"
#include "wuji_adsp_iface.h"
#include "wuji_audio.h"

extern "C" void
baldur_audio_start(void)
{
	/* Power audio rails (L12B 1.8V, L15B 1.8V, L1G 1.2V, B1B bob1) BEFORE
	 * releasing WCD9395 active-low reset on TLMM GPIO 161 (LOW 30us -> HIGH 30us). */
	uint32_t railMask = 0U;
	(void)baldur_rpmh_vote_audio_rails(&railMask);
	(void)baldur_tlmm_config_gpio(BALDUR_AUDIO_WCD_RST_GPIO, true, false, 0U, 7U);
	IODelay(30);
	(void)baldur_tlmm_set_out(BALDUR_AUDIO_WCD_RST_GPIO, true);
	IODelay(30);
	baldur_boot_log("baldur-audio: glue rails=0x%x wcd-rst(gpio%u)=1\r\n",
	                railMask, (unsigned)BALDUR_AUDIO_WCD_RST_GPIO);

	/* Start audio worker FIRST so "adsp_apps" GLINK channel is pre-registered before
	 * ADSP PAS cold-boots (prevents dropping ADSP's initial OPEN handshake). */
	wuji_audio_start();
	wuji_adsp_start();
}
