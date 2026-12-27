/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * SM8850P Hexagon HTP v81 NPU userspace smoke verifier (cdsp-smoke).
 * Tests IOKit BaldurCdsp status, Root PD INIT_ATTACH, DSPRPC_GET_DSP_INFO,
 * and 4 MiB coherent SMMU zero-copy DMA allocation + userspace mapping + read/write.
 */
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../package/BaldurCdsp/BaldurCdspAbi.h"

int main(void)
{
	io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault,
	                                               IOServiceMatching(BALDUR_CDSP_SERVICE_NAME));
	if (svc == IO_OBJECT_NULL) {
		fprintf(stderr, "cdsp-smoke: BaldurCdsp IOKit service not found (run: sudo sysctl -w hw.baldur_cdsp_probe=1)\n");
		return 1;
	}
	io_connect_t conn = IO_OBJECT_NULL;
	kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0U, &conn);
	IOObjectRelease(svc);
	if (kr != KERN_SUCCESS || conn == IO_OBJECT_NULL) {
		fprintf(stderr, "cdsp-smoke: IOServiceOpen failed kr=0x%x\n", kr);
		return 2;
	}

	struct baldur_cdsp_status_out st;
	memset(&st, 0, sizeof(st));
	size_t stSz = sizeof(st);
	kr = IOConnectCallStructMethod(conn, BALDUR_CDSP_SEL_GET_STATUS, NULL, 0U, &st, &stSz);
	if (kr || stSz != sizeof(st) || st.abi_version != BALDUR_CDSP_ABI_VERSION ||
	    !st.ready || st.stage != 9U || !st.glink_up || st.cb_reg != 1U ||
	    !st.attrs_valid || (st.smmu_cbfsr & 0x800001FEU)) {
		fprintf(stderr, "cdsp-smoke: GET_STATUS failed kr=0x%x ready=%u stage=%u cbfsr=0x%x\n",
		        kr, st.ready, st.stage, st.smmu_cbfsr);
		IOServiceClose(conn);
		return 3;
	}
	printf("cdsp-smoke: abi=%u ready=%u stage=%u cb_reg=%u bank=%u glink=%u ok=%u err=%u gfsr=0x%x cbfsr=0x%x\n",
	       st.abi_version, st.ready, st.stage, st.cb_reg, st.cb_bank, st.glink_up,
	       st.invoke_ok, st.invoke_err, st.smmu_gfsr, st.smmu_cbfsr);

	struct baldur_cdsp_attach_req areq;
	struct baldur_cdsp_attach_out aout;
	memset(&areq, 0, sizeof(areq));
	memset(&aout, 0, sizeof(aout));
	size_t aoutSz = sizeof(aout);
	kr = IOConnectCallStructMethod(conn, BALDUR_CDSP_SEL_INIT_ATTACH, &areq, sizeof(areq), &aout, &aoutSz);
	printf("cdsp-smoke: INIT_ATTACH kr=0x%x rv=%d client_id=%d pd=%u\n",
	       kr, aout.dsp_retval, aout.client_id, aout.pd);
	if (kr || aoutSz != sizeof(aout) || aout.dsp_retval || aout.pd || aout.client_id <= 0) {
		IOServiceClose(conn); return 7;
	}

	struct baldur_cdsp_dsp_info_out info;
	memset(&info, 0, sizeof(info));
	size_t infoSz = sizeof(info);
	kr = IOConnectCallStructMethod(conn, BALDUR_CDSP_SEL_GET_DSP_INFO, NULL, 0U, &info, &infoSz);
	printf("cdsp-smoke: INFO kr=%x rv=%d count=%u arch=%x hvx128=%u vtcmPage=%u hmxDepth=%u\n",
	       kr, info.dsp_retval, info.count, info.attrs[6], info.attrs[3], info.attrs[4], info.attrs[7]);
	if (kr || infoSz != sizeof(info) || info.dsp_retval || info.count != BALDUR_CDSP_MAX_DSP_ATTRS ||
	    !info.attrs[6] || info.attrs[6] != st.dsp_attrs[6]) {
		IOServiceClose(conn); return 8;
	}

	/* 4 MiB coherent SMMU zero-copy DMA allocation + IOConnectMapMemory64 round-trip */
	struct baldur_cdsp_alloc_dma_req dreq = { 4U * 1024U * 1024U, 0U, 0U };
	struct baldur_cdsp_alloc_dma_out dout;
	memset(&dout, 0, sizeof(dout));
	size_t doutSz = sizeof(dout);
	kr = IOConnectCallStructMethod(conn, BALDUR_CDSP_SEL_ALLOC_DMA, &dreq, sizeof(dreq), &dout, &doutSz);
	if (kr || doutSz != sizeof(dout) || !dout.handle || dout.size != dreq.size ||
	    dout.dsp_addr != ((UINT64_C(1) << 56) | dout.iova)) {
		fprintf(stderr, "cdsp-smoke: ALLOC_DMA 4MiB failed kr=0x%x\n", kr);
		IOServiceClose(conn);
		return 4;
	}
	mach_vm_address_t uva = 0;
	mach_vm_size_t usz = 0;
	kr = IOConnectMapMemory64(conn, dout.handle, mach_task_self(), &uva, &usz, kIOMapAnywhere);
	if (kr != KERN_SUCCESS || !uva || usz < dout.size) {
		fprintf(stderr, "cdsp-smoke: IOConnectMapMemory64 failed kr=0x%x\n", kr);
		IOServiceClose(conn);
		return 5;
	}
	volatile uint32_t *words = (volatile uint32_t *)(uintptr_t)uva;
	words[0] = 0x5A81C0DEU;
	words[(dout.size / 4U) - 1U] = 0xDEADBEEFU;
	const int dmaOk = (words[0] == 0x5A81C0DEU && words[(dout.size / 4U) - 1U] == 0xDEADBEEFU);
	printf("cdsp-smoke: DMA 4MiB handle=%u iova=0x%08x dsp_addr=0x%016llx size=%llu rw_ok=%d\n",
	       dout.handle, dout.iova, (unsigned long long)dout.dsp_addr, (unsigned long long)dout.size, dmaOk);
	kr = IOConnectUnmapMemory64(conn, dout.handle, mach_task_self(), uva);
	struct baldur_cdsp_free_dma_req freq = { dout.handle, 0U };
	if (!kr) kr = IOConnectCallStructMethod(conn, BALDUR_CDSP_SEL_FREE_DMA, &freq, sizeof(freq), NULL, NULL);

	IOServiceClose(conn);
	return dmaOk && !kr ? 0 : 6;
}
