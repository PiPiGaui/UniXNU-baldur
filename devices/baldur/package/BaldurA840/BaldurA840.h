// SPDX-License-Identifier: BSD-2-Clause-Patent
// BALDUR (TB323FU / SM8850P) Adreno 840v2 hardware GPU driver contract & cross-TU declarations.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
#include <IOKit/IOTypes.h>
class IOService;
class IOUserClient;
class OSDictionary;
class OSMetaClass;
extern "C" {
#endif

/* Public C contract (M4-CONTRACT.md section 2.2) */
void native_baldur_a840_start(void);
int baldur_a840_ready(void);
int baldur_a840_accel_ready(void);
uint32_t baldur_a840_chip_id(void);
uint32_t baldur_a840_issued(void);
uint32_t baldur_a840_retired(void);
uint32_t baldur_a840_prop_reads(void);

/* Last DCVS policy sample. The temperature is in tenths of a degree Celsius,
 * -1000 if unavailable. Source 1 is GPUSS, 2 is the CPU fallback, 0 is none.
 * Cap is the effective requested ceiling, not a measured GPU clock. */
int32_t baldur_a840_temp_dc(void);
uint32_t baldur_a840_temp_source(void);
uint32_t baldur_a840_thermal_tier(void);
uint32_t baldur_a840_cap_mhz(void);

/* Fence synchronization hooks for BaldurGopDisplay (M4-CONTRACT.md section 2.3) */
bool native_adreno_fences(uint32_t *submitted, uint32_t *retired);
bool native_adreno_fences_detail(uint32_t *submitted, uint32_t *retired, uint32_t *ring_retired);

/* Core bring-up & runtime engine entry points (BaldurA840Core.c) */
void baldur_a840_pool_reserve(void);
int baldur_a840_bringup_sync(int target_level);
uint32_t baldur_a840_input_bits(void);

#define BALDUR_GPU_MAX_BOS 16384u

int baldur_a840_open(void);
void baldur_a840_close(int client);
void baldur_a840_window(int client, uint64_t *start, uint64_t *size);
int baldur_a840_bo_alloc(int client, uint64_t bytes, uint32_t align_log2, uint64_t *handle);
int baldur_a840_bo_alloc_paged(int client, uint64_t *pages, uint32_t n, void *ref, uint64_t *handle);
void baldur_a840_bo_paged_fail(void);
bool baldur_a840_bo_has_slot(void);
void baldur_a840_flush_pages(const uint64_t *pages, uint32_t n);
int baldur_a840_bo_map(int client, uint64_t handle, uint64_t iova, uint32_t perm);
int baldur_a840_bo_free(int client, uint64_t handle);
int baldur_a840_bo_lease(int client, uint64_t handle, int delta, uint32_t *token, uint64_t *bytes, uint32_t *leases);
int baldur_a840_bo_unmap_lease(int client, uint64_t handle, uint32_t expected_token, uint32_t *token, uint32_t *leases);
int baldur_a840_token_phys(int client, uint32_t token, uint64_t *pa, uint64_t *bytes);
int baldur_a840_token_begin(int client, uint32_t token, uint64_t *pa, uint64_t *bytes, void **backing);
void baldur_a840_token_end(int client, uint32_t token, bool *still_leased);
int baldur_a840_bo_meta(int client, uint64_t handle, bool set, char *text, uint32_t *len);
/* Inline wire records, possibly unaligned. The UserClient verifies the ABI layout. */
struct baldur_a840_ib {
	uint64_t handle, iova, bytes;
};
int baldur_a840_submit(int client, const void *records, unsigned n, uint64_t *fence);
/* tb-wr=1 observes legacy method-19 manifests. Mode 2 permits trimming
 * unrelated work for an external copy, never BO reclamation or retirement. */
struct baldur_a840_access {
	uint64_t handle;
	uint32_t offset_pages, pages_and_flags;
};
bool baldur_a840_writers_enabled(void);
bool baldur_a840_frame_fences_enabled(void);
int baldur_a840_frame_fence(const uint32_t *sorted_pfns, unsigned count,
    uint32_t *target, uint32_t *retired, uint32_t *tail);
void baldur_a840_observe_source(uint64_t first, uint64_t mid, uint64_t last);
int baldur_a840_submit_traced(int client, const void *records, unsigned n, uint64_t *fence,
    const void *accesses, unsigned count, bool complete);
int baldur_a840_wait(uint64_t fence, uint64_t timeout_ns);
uint64_t baldur_a840_timestamp(void);
void baldur_a840_set_status_page(void *va);
void baldur_a840_status_counts(uint64_t *faults, uint64_t *suspends);
void baldur_a840_sleep_quiesce(bool entering);
/* On success transfer the IOMallocData page array and descriptor reference
 * to the BO. On failure both still belong to the caller. */
int baldur_a840_bo_import(int client, uint64_t *pages, uint32_t n, void *ref, bool readonly, bool scanout,
                          uint64_t *handle);

/* Helpers implemented in BaldurA840Uc.cpp for BaldurA840Core.c */
void baldur_a840_release_ref(void *ref, bool scanout);
void baldur_a840_io_free_data(void *ptr, uint32_t len);
uint64_t baldur_a840_alloc_contig(uint64_t bytes, uint64_t *pa);
uint32_t baldur_a840_read_paged_u32(void *ref, uint64_t off, uint64_t pa);

#ifdef __cplusplus
/* IOKit UserClient / AGXAccelerator hooks across BaldurA840Uc.cpp, BaldurA840Accel.cpp, BaldurA840Start.cpp */
IOService *baldur_a840_published_service(void);
IOReturn baldur_a840_new_client(IOService *owner, task_t owningTask, void *securityID,
                                UInt32 type, OSDictionary *properties, IOUserClient **handler);
void baldur_a840_uc_publish(void);

const OSMetaClass *native_baldur_a840_accel_parent(void);
IOService *baldur_a840_accel_allocate(void);
uint32_t baldur_a840_accel_instance_size(void);
}
#endif
